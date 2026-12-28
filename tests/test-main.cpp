// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Automated unit tests for WINOME core modules.

#include "app-grid.h"
#include "app-grid-layout.h"
#include "app-index.h"
#include "appbar-worker.h"
#include "tray-host.h"
#include "touchpad-gestures.h"
#include "background-apps.h"
#include "cairo-utils.h"
#include "config.h"
#include "crash-dialog.h"
#include "debug-runtime.h"
#include "dev-modules.h"
#include "diagnostics-export.h"
#include "end-session-dialog.h"
#include "../ctl/ctl-protocol.h"
#include "fonts.h"
#include "winome-fonts.h"
#include "host-utils.h"
#include "hot-corner.h"
#include "i18n.h"
#include "json-lite.h"
#include "jump-list.h"
#include "win32-string.h"
#include "winome-i18n.h"
#include "live-wallpaper.h"
#include "osd-window.h"
#include "wallpaper-resolver.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "notifications.h"
#include "overview-dash.h"
#include "overview-layout.h"
#include "overview-search.h"
#include "overview-secondary.h"
#include "dcomp-wallpaper-layer.h"
#include "overview-thumbs.h"
#include "overview-trigger.h"
#include "fullscreen-watcher.h"
#include "winome-version.h"
#include "perf-metrics.h"
#include "plugin-host.h"
#include "power-modes.h"
#include "quick-settings.h"
#include "run-dialog.h"
#include "settings-window.h"
#include "../settings/settings-sync.h"
#include "shell-ipc.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "st-engine.h"
#include "anim-driver.h"
#include "swipe-tracker.h"
#include "ui-scale.h"
#include "system-status.h"
#include "systray.h"
#include "virtual-desktop.h"
#include "workspace-manager.h"
#include "wifi-networks.h"
#include "window-theming.h"
#include "win-event-hook.h"
#include "winrt-bridge.h"
#include "worker-protocol.h"
#include "worker-service-client.h"
#include "worker-shm.h"
#include "worker-supervisor.h"

#include <cmath>
#include <zlib.h>

#include <windows.h>
#include <d3d11.h>
#include <dcomptypes.h>
#include <dxgi1_3.h>
#include <dwmapi.h>
#include <glib.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check_true(bool cond, const char* expr, const char* file, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL %s:%d: expected %s\n", file, line, expr);
    ++g_failures;
  }
}

void check_streq(const char* actual, const char* expected, const char* file, int line) {
  if ((actual == nullptr) != (expected == nullptr) ||
      (actual != nullptr && std::strcmp(actual, expected) != 0)) {
    std::fprintf(stderr, "FAIL %s:%d: got \"%s\", expected \"%s\"\n",
                 file, line,
                 actual ? actual : "<null>",
                 expected ? expected : "<null>");
    ++g_failures;
  }
}

#define CHECK(cond) check_true((cond), #cond, __FILE__, __LINE__)
#define CHECK_STREQ(a, b) check_streq((a), (b), __FILE__, __LINE__)

struct ScopedTempConfigDir {
  std::wstring dir;
  ScopedTempConfigDir() {
    wchar_t tmp[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n > 0 && n < MAX_PATH) {
      dir = std::wstring(tmp) + L"winome_test_" +
            std::to_wstring(GetCurrentProcessId());
      CreateDirectoryW(dir.c_str(), nullptr);
      SetEnvironmentVariableW(L"WINOME_CONFIG_DIR", dir.c_str());
    }
  }
  ~ScopedTempConfigDir() {
    SetEnvironmentVariableW(L"WINOME_CONFIG_DIR", nullptr);
    if (!dir.empty()) {
      DeleteFileW((dir + L"\\config.json").c_str());
      DeleteFileW((dir + L"\\config.json.tmp").c_str());
      DeleteFileW((dir + L"\\app-grid-layout.json").c_str());
      DeleteFileW((dir + L"\\app-grid-layout.json.tmp").c_str());
      RemoveDirectoryW(dir.c_str());
    }
  }
};

void test_config_roundtrip() {
  winome::WinomeConfig def;
  CHECK(def.end_session_confirm == true);
  CHECK(def.overview_window_blacklist == true);
  CHECK(def.live_wallpaper_mode == "live");
  CHECK(def.dash_isolate_workspaces == false);
  CHECK(def.auto_elevate == true);
  CHECK(def.show_battery_percentage == false);
  CHECK(def.tray_location == "panel");
  CHECK(def.unify_dark_titlebars == false);
  CHECK(def.unify_rounded_corners == false);
  CHECK(def.follow_windows_accent == false);
  CHECK(def.shell_theme_mode == "dark");
  CHECK(def.font_profile == "system");
  CHECK(def.sync_windows_primary_display == false);
  CHECK(def.start_in_overview == true);
  CHECK(def.clock_show_date == true);
  CHECK(def.clock_show_weekday == false);

  winome::WinomeConfig src;
  src.language = "zh";
  src.clock_format = "24h";
  src.clock_show_date = false;
  src.clock_show_weekday = true;
  src.clock_show_seconds = true;
  src.show_battery_percentage = true;
  src.tray_location = "quick_settings";
  src.hot_corner_enabled = false;
  src.hot_corner_cooldown_ms = 1250;
  src.win_key_overview = false;
  src.start_in_overview = false;
  src.auto_elevate = false;
  src.overview_window_blacklist = false;
  src.live_wallpaper_mode = "snapshot";
  src.dash_isolate_workspaces = true;
  src.multi_monitor_panels = false;
  src.sync_windows_primary_display = true;
  src.end_session_confirm = false;
  src.unify_dark_titlebars = true;
  src.unify_rounded_corners = true;
  src.follow_windows_accent = true;
  src.shell_theme_mode = "auto";
  src.font_profile = "adwaita";
  src.pinned_apps = {
    "C:\\Program Files\\\"Demo\"\\demo.exe",
    "notepad.exe",
    "\xE8\x85\xBE\xE8\xAE\xAF\xE4\xBC\x9A\xE8\xAE\xAE",  // UTF-8 Chinese
  };

  std::string json = winome::serialize_config(src);
  winome::WinomeConfig dst;
  CHECK(winome::parse_config(json, &dst));
  CHECK(dst.language == src.language);
  CHECK(dst.clock_format == src.clock_format);
  CHECK(dst.clock_show_date == src.clock_show_date);
  CHECK(dst.clock_show_weekday == src.clock_show_weekday);
  CHECK(dst.clock_show_seconds == src.clock_show_seconds);
  CHECK(dst.show_battery_percentage == src.show_battery_percentage);
  CHECK(dst.tray_location == src.tray_location);
  CHECK(dst.hot_corner_enabled == src.hot_corner_enabled);
  CHECK(dst.hot_corner_cooldown_ms == src.hot_corner_cooldown_ms);
  CHECK(dst.win_key_overview == src.win_key_overview);
  CHECK(dst.start_in_overview == src.start_in_overview);
  CHECK(dst.auto_elevate == src.auto_elevate);
  CHECK(dst.overview_window_blacklist == src.overview_window_blacklist);
  CHECK(dst.live_wallpaper_mode == src.live_wallpaper_mode);
  CHECK(dst.dash_isolate_workspaces == src.dash_isolate_workspaces);
  CHECK(dst.multi_monitor_panels == src.multi_monitor_panels);
  CHECK(dst.sync_windows_primary_display == src.sync_windows_primary_display);
  CHECK(dst.end_session_confirm == src.end_session_confirm);
  CHECK(dst.unify_dark_titlebars == src.unify_dark_titlebars);
  CHECK(dst.unify_rounded_corners == src.unify_rounded_corners);
  CHECK(dst.follow_windows_accent == src.follow_windows_accent);
  CHECK(dst.shell_theme_mode == src.shell_theme_mode);
  CHECK(dst.font_profile == src.font_profile);
  CHECK(dst.pinned_apps == src.pinned_apps);

  // Legacy configs without new keys preserve safe defaults.
  winome::WinomeConfig legacy;
  CHECK(winome::parse_config("{\"language\":\"en\"}", &legacy));
  CHECK(legacy.end_session_confirm == true);
  CHECK(legacy.start_in_overview == true);
  CHECK(legacy.auto_elevate == true);
  CHECK(legacy.overview_window_blacklist == true);
  CHECK(legacy.live_wallpaper_mode == "live");
  CHECK(legacy.dash_isolate_workspaces == false);
  CHECK(legacy.clock_show_date == true);
  CHECK(legacy.clock_show_weekday == false);
  CHECK(legacy.sync_windows_primary_display == false);
  CHECK(legacy.unify_dark_titlebars == false);
  CHECK(legacy.unify_rounded_corners == false);
  CHECK(legacy.follow_windows_accent == false);
  CHECK(legacy.shell_theme_mode == "dark");
  CHECK(legacy.font_profile == "system");

  // Startup auto-elevation & relaunch command-line quoting helpers.
  CHECK(winome::should_attempt_auto_elevate(true, false, false));
  CHECK(!winome::should_attempt_auto_elevate(false, false, false));
  CHECK(!winome::should_attempt_auto_elevate(true, true, false));
  CHECK(!winome::should_attempt_auto_elevate(true, false, true));
  CHECK(winome::build_elevated_relaunch_args({}) == L"--no-elevate");
  CHECK(winome::build_elevated_relaunch_args({L"--no-elevate"}) ==
        L"--no-elevate");
  CHECK(winome::build_elevated_relaunch_args(
            {L"--safe-mode", L"C:\\My Folder\\arg\"x", L"--no-elevate"}) ==
        L"--safe-mode \"C:\\My Folder\\arg\\\"x\" --no-elevate");

  // GNOME-style default startup Overview policy & CLI overrides.
  CHECK(winome::should_open_overview_on_startup(true, false, false, false, false));
  CHECK(!winome::should_open_overview_on_startup(false, false, false, false, false));
  CHECK(winome::should_open_overview_on_startup(false, true, false, false, false));
  CHECK(!winome::should_open_overview_on_startup(true, true, true, false, false));
  CHECK(!winome::should_open_overview_on_startup(true, false, false, true, false));
  CHECK(!winome::should_open_overview_on_startup(true, false, false, false, true));
  CHECK(winome::should_open_overview_on_startup(true, true, false, true, true));

  // Bounded startup Overview readiness gate (VD + App Index).
  CHECK(!winome::should_wait_for_startup_overview_ready(true, true, 0, 800));
  CHECK(winome::should_wait_for_startup_overview_ready(false, true, 0, 800));
  CHECK(winome::should_wait_for_startup_overview_ready(true, false, 200, 800));
  CHECK(winome::should_wait_for_startup_overview_ready(false, false, 799, 800));
  CHECK(!winome::should_wait_for_startup_overview_ready(false, false, 800, 800));
  CHECK(!winome::should_wait_for_startup_overview_ready(true, false, 1200, 800));
}

void test_config_sanitization_and_unknown_keys() {
  winome::WinomeConfig out;
  CHECK(!winome::parse_config("", &out));
  CHECK(!winome::parse_config("not json", &out));

  const std::string json = R"({
    "future_obj": {"nested": [1, true, null, "x"]},
    "language": "fr",
    "clock_format": "99h",
    "tray_location": "bottom_dock",
    "live_wallpaper_mode": "invalid_mode",
    "hot_corner_cooldown_ms": -50,
    "show_battery_percentage": true,
    "unknown_num": 42,
    "pinned_apps": ["a.exe", "b\\c.exe"]
  })";
  CHECK(winome::parse_config(json, &out));
  CHECK(out.language == "auto");
  CHECK(out.clock_format == "auto");
  CHECK(out.tray_location == "panel");
  CHECK(out.live_wallpaper_mode == "live");
  CHECK(out.hot_corner_cooldown_ms == 100);
  CHECK(out.show_battery_percentage == true);
  CHECK(out.pinned_apps.size() == 2);
  CHECK(out.pinned_apps[0] == "a.exe");
  CHECK(out.pinned_apps[1] == "b\\c.exe");

  winome::WinomeConfig hi;
  CHECK(winome::parse_config(R"({"hot_corner_cooldown_ms": 99999})", &hi));
  CHECK(hi.hot_corner_cooldown_ms == 5000);
}

void test_config_persistence_and_i18n(ScopedTempConfigDir* /*temp_dir*/) {
  int notify_count = 0;
  winome::ConfigListener cb = [](void* ud) {
    ++(*static_cast<int*>(ud));
  };
  winome::add_config_listener(cb, &notify_count);

  winome::WinomeConfig zh_cfg = winome::get_config();
  zh_cfg.language = "zh";
  zh_cfg.clock_show_seconds = true;
  CHECK(winome::update_config(zh_cfg));
  CHECK(notify_count == 1);
  CHECK_STREQ(winome::current_language(), "zh");
  CHECK(winome::is_zh());
  CHECK_STREQ(winome::tr("Settings", "设置"), "设置");

  winome::WinomeConfig en_cfg = zh_cfg;
  en_cfg.language = "en";
  CHECK(winome::update_config(en_cfg));
  CHECK(notify_count == 2);
  CHECK_STREQ(winome::current_language(), "en");
  CHECK(!winome::is_zh());
  CHECK_STREQ(winome::tr("Settings", "设置"), "Settings");

  CHECK(winome::reload_config());
  CHECK(notify_count == 3);
  CHECK(winome::get_config().language == "en");
  CHECK(winome::get_config().clock_show_seconds == true);

  winome::remove_config_listener(cb, &notify_count);
}

void test_wifi_ssid_decoding() {
  char out[129] = {};

  // Empty and hidden networks.
  winome_wifi_decode_ssid(nullptr, 0, out, sizeof(out));
  CHECK_STREQ(out, "");

  const guint8 zeros[6] = {0, 0, 0, 0, 0, 0};
  winome_wifi_decode_ssid(zeros, sizeof(zeros), out, sizeof(out));
  CHECK_STREQ(out, "");

  // Overlong (> 32 bytes) rejected.
  const guint8 overlong[33] = {
    '1','2','3','4','5','6','7','8','9','0',
    '1','2','3','4','5','6','7','8','9','0',
    '1','2','3','4','5','6','7','8','9','0',
    '1','2','3'
  };
  winome_wifi_decode_ssid(overlong, 33, out, sizeof(out));
  CHECK_STREQ(out, "");

  // Exact 32-byte IEEE 802.11 maximum SSID preserved.
  winome_wifi_decode_ssid(overlong, 32, out, sizeof(out));
  CHECK_STREQ(out, "12345678901234567890123456789012");

  // Valid UTF-8 Chinese SSID.
  const char* utf8_cn = "\xE5\xAE\xB6\xE9\x87\x8CWiFi";
  winome_wifi_decode_ssid(reinterpret_cast<const guint8*>(utf8_cn),
                          std::strlen(utf8_cn), out, sizeof(out));
  CHECK_STREQ(out, utf8_cn);

  // Non-UTF-8 Windows-1252 / Latin-1 ("Caf\xe9" -> "Café").
  const guint8 latin1[4] = {'C', 'a', 'f', 0xE9};
  winome_wifi_decode_ssid(latin1, 4, out, sizeof(out));
  CHECK_STREQ(out, "Caf\xC3\xA9");

  // Small buffer truncation never overflows and always NUL-terminates.
  char tiny[4] = {'x', 'x', 'x', 'x'};
  winome_wifi_decode_ssid(reinterpret_cast<const guint8*>("OfficeNet"),
                          9, tiny, sizeof(tiny));
  CHECK_STREQ(tiny, "Off");
}

double slot_width(const winome::OvSlot& s) {
  return static_cast<double>(s.window.rect.right - s.window.rect.left) * s.scale;
}

double slot_height(const winome::OvSlot& s) {
  return static_cast<double>(s.window.rect.bottom - s.window.rect.top) * s.scale;
}

bool rects_overlap(const winome::OvSlot& a, const winome::OvSlot& b) {
  constexpr double kEps = 0.5;
  const double aw = slot_width(a), ah = slot_height(a);
  const double bw = slot_width(b), bh = slot_height(b);
  const double ox = std::min(a.x + aw, b.x + bw) - std::max(a.x, b.x);
  const double oy = std::min(a.y + ah, b.y + bh) - std::max(a.y, b.y);
  return ox > kEps && oy > kEps;
}

void test_overview_layout_geometry() {
  const RECT monitor{0, 0, 1920, 1080};
  const RECT workarea{0, 32, 1920, 1080};
  const RECT picker{160, 80, 1760, 960};

  // Empty case.
  {
    std::vector<winome::OvSlot> slots;
    winome::overview_compute_slots({}, monitor, workarea, picker, 30.0, 30.0, &slots);
    CHECK(slots.empty());
  }

  // Zero-size window entry mixed with normal window never produces NaN/Inf.
  {
    std::vector<winome::OvWindowInfo> bad = {
      {nullptr, RECT{0, 0, 0, 0}},
      {nullptr, RECT{0, 0, 1280, 720}},
    };
    std::vector<winome::OvSlot> slots;
    winome::overview_compute_slots(bad, monitor, workarea, picker, 30.0, 30.0, &slots);
    CHECK(slots.size() == bad.size());
    for (const auto& s : slots) {
      CHECK(std::isfinite(s.x) && std::isfinite(s.y));
      CHECK(std::isfinite(s.scale) && s.scale >= 0.0);
    }
  }

  // Sweep counts 1..13 across a typical picker box.
  for (int n : {1, 2, 3, 4, 5, 7, 10, 13}) {
    std::vector<winome::OvWindowInfo> wins;
    for (int i = 0; i < n; ++i) {
      int w = 800 + (i % 4) * 280;
      int h = 600 + ((i + 1) % 3) * 220;
      wins.push_back({nullptr, RECT{0, 0, w, h}});
    }
    std::vector<winome::OvSlot> slots;
    winome::overview_compute_slots(wins, monitor, workarea, picker, 36.0, 36.0, &slots);
    CHECK(static_cast<int>(slots.size()) == n);
    for (size_t i = 0; i < slots.size(); ++i) {
      const auto& s = slots[i];
      const double sw = slot_width(s);
      const double sh = slot_height(s);
      CHECK(sw > 0.0 && sh > 0.0);
      CHECK(s.scale > 0.0 && s.scale <= 0.951);
      CHECK(s.x >= picker.left - 1.5 && s.y >= picker.top - 1.5);
      CHECK(s.x + sw <= picker.right + 1.5 && s.y + sh <= picker.bottom + 1.5);
      for (size_t j = i + 1; j < slots.size(); ++j)
        CHECK(!rects_overlap(s, slots[j]));
    }
  }

  // Mini workspace-thumbnail occlusion clipping (prevents DWM mini-previews
  // from bleeding through expanding/shrinking workspace backgrounds).
  {
    const RECT mini{800, 140, 920, 220};  // 120x80 mini preview
    const SIZE src{1200, 800};

    // 1. Settled WINDOW_PICKER: workspace box sits cleanly below thumbnails.
    {
      std::vector<RECT> boxes = {RECT{335, 240, 1585, 930}};
      auto res = winome::compute_mini_thumb_clip(mini, src, boxes);
      CHECK(res.visible);
      CHECK(res.dest_rect.left == 800 && res.dest_rect.top == 140 &&
            res.dest_rect.right == 920 && res.dest_rect.bottom == 220);
      CHECK(res.src_rect.left == 0 && res.src_rect.top == 0 &&
            res.src_rect.right == 1200 && res.src_rect.bottom == 800);
    }

    // 2. Fullscreen / early-open / late-close: completely covered -> hidden.
    {
      std::vector<RECT> boxes = {RECT{0, 32, 1920, 1080}};
      auto res = winome::compute_mini_thumb_clip(mini, src, boxes);
      CHECK(!res.visible);
    }

    // 3. Mid-open / mid-close: active workspace box cuts across y = 180 ->
    // only top strip [140..180] and top half of source [0..400] stay visible.
    {
      std::vector<RECT> boxes = {RECT{200, 180, 1720, 1000}};
      auto res = winome::compute_mini_thumb_clip(mini, src, boxes);
      CHECK(res.visible);
      CHECK(res.dest_rect.left == 800 && res.dest_rect.top == 140 &&
            res.dest_rect.right == 920 && res.dest_rect.bottom == 180);
      CHECK(res.src_rect.left == 0 && res.src_rect.top == 0 &&
            res.src_rect.right == 1200 && res.src_rect.bottom == 400);
    }

    // 4. Multi-box occlusion (left/right workspace cards in APP_GRID): disjoint side strip retained.
    {
      std::vector<RECT> boxes = {
          RECT{700, 120, 840, 270},   // covers [800..840]
          RECT{900, 120, 1060, 270},  // covers [900..920]
      };
      auto res = winome::compute_mini_thumb_clip(mini, src, boxes);
      CHECK(res.visible);
      CHECK(res.dest_rect.left == 840 && res.dest_rect.right == 900 &&
            res.dest_rect.top == 140 && res.dest_rect.bottom == 220);
      CHECK(res.src_rect.left == 400 && res.src_rect.right == 1000);
    }

    // 5. Unknown source size: unoccluded ok, partially occluded must stay hidden.
    {
      std::vector<RECT> below = {RECT{335, 240, 1585, 930}};
      CHECK(winome::compute_mini_thumb_clip(mini, SIZE{0, 0}, below).visible);
      std::vector<RECT> overlap = {RECT{200, 180, 1720, 1000}};
      CHECK(!winome::compute_mini_thumb_clip(mini, SIZE{0, 0}, overlap).visible);
    }

    // 6. Sub-2px sliver near moving edge is suppressed.
    {
      std::vector<RECT> sliver = {RECT{200, 141, 1720, 1000}};
      CHECK(!winome::compute_mini_thumb_clip(mini, src, sliver).visible);
    }

    // 7. Coverage & overlap helpers for thumbnails occlusion gating.
    {
      const RECT thumbs{740, 130, 1180, 226};
      std::vector<RECT> full = {RECT{0, 32, 1920, 1080}};
      std::vector<RECT> mid = {RECT{200, 180, 1720, 1000}};
      std::vector<RECT> settled = {RECT{335, 240, 1585, 930}};
      CHECK(winome::is_rect_fully_covered_by_boxes(thumbs, full));
      CHECK(winome::is_rect_overlapping_any_box(thumbs, full));
      CHECK(!winome::is_rect_fully_covered_by_boxes(thumbs, mid));
      CHECK(winome::is_rect_overlapping_any_box(thumbs, mid));
      CHECK(!winome::is_rect_fully_covered_by_boxes(thumbs, settled));
      CHECK(!winome::is_rect_overlapping_any_box(thumbs, settled));
    }

    // 8. Pivot transform matching GNOME Shell ThumbnailsBox APP_GRID animation
    //    (pivot=(0.5, 0.5), scale=0.5, translate_y=+height/2).
    {
      const RECT thumbs{740, 120, 1180, 220};  // center = (960, 170), h = 100
      const RECT id = winome::transform_rect_around_pivot(thumbs, 960.0, 170.0, 1.0, 0.0);
      CHECK(EqualRect(&id, &thumbs));

      const RECT shrunk = winome::transform_rect_around_pivot(thumbs, 960.0, 170.0, 0.5, 50.0);
      CHECK(shrunk.left == 850 && shrunk.right == 1070);
      CHECK(shrunk.top == 195 && shrunk.bottom == 245);
    }

    // 9. Workarea wallpaper projection (GNOME shell-workspace-background.c):
    //    at t=0 (1920x1048 below 32px panel), 1920x1080 wallpaper must land at
    //    (0, -32, 1920, 1080) with zero vertical shift against live desktop.
    {
      const double ratio = 32.0 / 1048.0;
      const auto full = winome::compute_workarea_wallpaper_draw_rect(
          0.0, 0.0, 1920.0, 1048.0, 1920.0, 1080.0, ratio);
      CHECK(std::abs(full.x - 0.0) < 0.01);
      CHECK(std::abs(full.y - (-32.0)) < 0.01);
      CHECK(std::abs(full.w - 1920.0) < 0.01);
      CHECK(std::abs(full.h - 1080.0) < 0.01);

      // Scaled workspace card preserves exact top-panel crop ratio.
      const auto picker = winome::compute_workarea_wallpaper_draw_rect(
          274.0, 181.0, 1372.0, 749.0, 1920.0, 1080.0, ratio);
      const double expected_top = 181.0 - 749.0 * ratio;
      CHECK(std::abs(picker.y - expected_top) < 0.5);
      CHECK(picker.w >= 1372.0 - 0.1 && picker.h >= 749.0 * (1.0 + ratio) - 0.1);

      // Fill mode on taller-than-16:9 image (2500x2071 on 1920x1080) matches
      // Windows Explorer's top-biased 1/3 vertical crop so newly switched
      // wallpapers align before Explorer finishes writing CachedImage.
      const auto tall_fill = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 2500.0, 2071.0, ratio,
          winome::WallpaperFit::Fill);
      const double tall_scale = 1920.0 / 2500.0;
      const double tall_h = 2071.0 * tall_scale;
      const double expected_tall_y = -32.0 + (1080.0 - tall_h) / 3.0;
      CHECK(std::abs(tall_fill.x - 0.0) < 0.1);
      CHECK(std::abs(tall_fill.w - 1920.0) < 0.1);
      CHECK(std::abs(tall_fill.h - tall_h) < 0.1);
      CHECK(std::abs(tall_fill.y - expected_tall_y) < 0.1);

      // Fit mode (contain) centers a 4:3 image inside 16:9 with background fill.
      const auto fit_r = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 1200.0, 900.0, ratio,
          winome::WallpaperFit::Fit);
      CHECK(fit_r.needs_bg_fill && !fit_r.repeat_tile);
      CHECK(std::abs(fit_r.h - 1080.0) < 0.1);
      CHECK(std::abs(fit_r.w - 1440.0) < 0.1);
      CHECK(std::abs(fit_r.x - 240.0) < 0.1);

      // Stretch fills the full monitor box non-uniformly.
      const auto stretch_r = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 800.0, 800.0, ratio,
          winome::WallpaperFit::Stretch);
      CHECK(!stretch_r.needs_bg_fill && !stretch_r.repeat_tile);
      CHECK(std::abs(stretch_r.w - 1920.0) < 0.1 &&
            std::abs(stretch_r.h - 1080.0) < 0.1);

      // Center preserves 1:1 native pixel scale on full-size card.
      const auto center_r = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 600.0, 400.0, ratio,
          winome::WallpaperFit::Center, 1920.0, 1080.0);
      CHECK(center_r.needs_bg_fill && !center_r.repeat_tile);
      CHECK(std::abs(center_r.w - 600.0) < 0.1 &&
            std::abs(center_r.h - 400.0) < 0.1);

      // Tile enables repeat_tile anchored at monitor origin.
      const auto tile_r = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 256.0, 256.0, ratio,
          winome::WallpaperFit::Tile, 1920.0, 1080.0);
      CHECK(tile_r.repeat_tile && tile_r.needs_bg_fill);
      CHECK(std::abs(tile_r.w - 256.0) < 0.1 &&
            std::abs(tile_r.h - 256.0) < 0.1);

      // Span maps a 3840x1080 dual-monitor image onto the right monitor cleanly.
      const RECT right_mon = {1920, 0, 3840, 1080};
      const RECT virt_rc = {0, 0, 3840, 1080};
      const auto span_r = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 3840.0, 1080.0, ratio,
          winome::WallpaperFit::Span, 1920.0, 1080.0, &right_mon, &virt_rc);
      CHECK(std::abs(span_r.x - (-1920.0)) < 0.1);
      CHECK(std::abs(span_r.w - 3840.0) < 0.1 &&
            std::abs(span_r.h - 1080.0) < 0.1);

      // Registry WallpaperStyle + TileWallpaper parser.
      CHECK(winome::parse_wallpaper_fit_from_registry(L"10", L"0") ==
            winome::WallpaperFit::Fill);
      CHECK(winome::parse_wallpaper_fit_from_registry(L"6", L"0") ==
            winome::WallpaperFit::Fit);
      CHECK(winome::parse_wallpaper_fit_from_registry(L"2", L"0") ==
            winome::WallpaperFit::Stretch);
      CHECK(winome::parse_wallpaper_fit_from_registry(L"0", L"0") ==
            winome::WallpaperFit::Center);
      CHECK(winome::parse_wallpaper_fit_from_registry(L"0", L"1") ==
            winome::WallpaperFit::Tile);
      CHECK(winome::parse_wallpaper_fit_from_registry(L"22", L"0") ==
            winome::WallpaperFit::Span);

      // RecoverySnapshot v2 multi-monitor & parked-workspace round-trip.
      winome::RecoverySnapshot rsnap;
      rsnap.valid = true;
      rsnap.taskbar_state = 1;  // ABS_AUTOHIDE
      rsnap.primary_work = RECT{0, 0, 1920, 1080};
      rsnap.extra_works.push_back(RECT{1920, 0, 3840, 1080});
      rsnap.extra_works.push_back(RECT{-1920, 0, 0, 1080});
      rsnap.parked_workspaces = true;
      const std::string rjson = winome::serialize_recovery_snapshot(rsnap);
      winome::RecoverySnapshot rparsed;
      CHECK(winome::parse_recovery_snapshot(rjson, &rparsed));
      CHECK(rparsed.valid && rparsed.taskbar_state == 1);
      CHECK(rparsed.parked_workspaces);
      CHECK(rparsed.extra_works.size() == 2);
      CHECK(rparsed.extra_works[0].left == 1920 &&
            rparsed.extra_works[1].left == -1920);
    }
  }
}

void test_wifi_profile_xml() {
  char* wpa = winome_wifi_build_profile_xml("Café & \"Home\" <5G>", "p&w<d>1'", FALSE);
  CHECK(wpa != nullptr);
  if (wpa != nullptr) {
    CHECK(std::strstr(wpa, "<name>Café &amp; &quot;Home&quot; &lt;5G&gt;</name>") != nullptr);
    CHECK(std::strstr(wpa, "<authentication>WPA2PSK</authentication>") != nullptr);
    CHECK(std::strstr(wpa, "<encryption>AES</encryption>") != nullptr);
    CHECK(std::strstr(wpa, "<keyMaterial>p&amp;w&lt;d&gt;1&apos;</keyMaterial>") != nullptr);
    CHECK(std::strstr(wpa, "<hex>436166C3A920262022486F6D6522203C35473E</hex>") != nullptr);
    g_free(wpa);
  }

  char* open = winome_wifi_build_profile_xml("GuestWifi", "", TRUE);
  CHECK(open != nullptr);
  if (open != nullptr) {
    CHECK(std::strstr(open, "<authentication>open</authentication>") != nullptr);
    CHECK(std::strstr(open, "<encryption>none</encryption>") != nullptr);
    CHECK(std::strstr(open, "<sharedKey>") == nullptr);
    g_free(open);
  }

  CHECK(winome_wifi_build_profile_xml("", "secret", FALSE) == nullptr);
}

void test_notification_age_formatting() {
  const int64_t now = 1700000000;
  CHECK(winome::format_notification_age(now - 20, now, false) == "Just now");
  CHECK(winome::format_notification_age(now - 20, now, true) == "刚刚");
  CHECK(winome::format_notification_age(now - 300, now, false) == "5m");
  CHECK(winome::format_notification_age(now - 300, now, true) == "5 分钟前");
  CHECK(winome::format_notification_age(now - 7200, now, false) == "2h");
  CHECK(winome::format_notification_age(now - 7200, now, true) == "2 小时前");
  CHECK(winome::format_notification_age(now - 172800, now, false) == "2d");
  CHECK(winome::format_notification_age(now - 172800, now, true) == "2 天前");
}

void test_systray_filtering_and_fallback() {
  CHECK(winome::is_system_builtin_tray_item("Show hidden icons", ""));
  CHECK(winome::is_system_builtin_tray_item("显示隐藏的图标", ""));
  CHECK(winome::is_system_builtin_tray_item("Volume", "SystemTrayIcon"));
  CHECK(winome::is_system_builtin_tray_item("Battery status: 98% remaining", ""));
  CHECK(!winome::is_system_builtin_tray_item("BatteryMon Pro", ""));
  CHECK(!winome::is_system_builtin_tray_item("Steam - Updates", "NotifyItemIcon_1"));
  CHECK(!winome::is_system_builtin_tray_item("WeChat", ""));

  CHECK_STREQ(winome::tray_fallback_icon_name("NVIDIA Settings", ""),
              "video-display-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Steam", ""),
              "applications-games-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("OneDrive - Personal", ""),
              "weather-overcast-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Clash Verge", ""),
              "network-wired-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Microsoft Pinyin IME", ""),
              "input-keyboard-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Unknown Utility", ""),
              "application-x-executable-symbolic");
}

void test_config_listener_updates() {
  int notifications = 0;
  auto listener = [](void* ud) {
    int* n = static_cast<int*>(ud);
    ++(*n);
  };
  winome::add_config_listener(listener, &notifications);
  winome::WinomeConfig updated = winome::get_config();
  updated.show_battery_percentage = !updated.show_battery_percentage;
  updated.clock_show_seconds = !updated.clock_show_seconds;
  winome::update_config(updated);
  CHECK(notifications >= 1);
  CHECK(winome::get_config().show_battery_percentage == updated.show_battery_percentage);
  winome::remove_config_listener(listener, &notifications);
}

void test_monitor_manager_geometry() {
  RECT mon{1920, 0, 3840, 1080};
  RECT work = winome::compute_panel_work_area(mon, 32);
  CHECK(work.left == 1920);
  CHECK(work.top == 32);
  CHECK(work.right == 3840);
  CHECK(work.bottom == 1080);

  winome::MonitorDescriptor d1;
  d1.monitor_rect = mon;
  d1.dpi_x = 96;
  d1.dpi_y = 96;
  d1.is_primary = true;

  winome::MonitorDescriptor d2 = d1;
  std::vector<winome::MonitorDescriptor> a{d1};
  std::vector<winome::MonitorDescriptor> b{d2};
  CHECK(winome::same_monitor_topology(a, b));
  b[0].dpi_x = 144;
  CHECK(!winome::same_monitor_topology(a, b));

  auto live = winome::enumerate_monitors();
  CHECK(!live.empty());
  if (!live.empty())
    CHECK(live[0].is_primary);
}

void test_virtual_desktop_profiles() {
  auto win10 = winome::vd::vtable_slots_for_build(19045);
  CHECK(!win10.can_manage_desktops);
  CHECK(win10.create_desktop == -1);
  CHECK(win10.remove_desktop == -1);

  auto win11_23h2 = winome::vd::vtable_slots_for_build(22621);
  CHECK(win11_23h2.can_manage_desktops);
  CHECK(win11_23h2.move_view_to_desktop == 4);
  CHECK(win11_23h2.create_desktop == 10);
  CHECK(win11_23h2.remove_desktop == 12);

  auto win11_24h2 = winome::vd::vtable_slots_for_build(26100);
  CHECK(win11_24h2.can_manage_desktops);
  CHECK(win11_24h2.move_view_to_desktop == 4);
  CHECK(win11_24h2.create_desktop == 11);
  CHECK(win11_24h2.remove_desktop == 13);

  CHECK(winome::vd::windows_build_number() > 0);
}

void test_app_index_and_lru_cache() {
  CHECK(winome::is_ignored_shortcut_name("uninstall my app"));
  CHECK(winome::is_ignored_shortcut_name("卸载某某软件"));
  CHECK(!winome::is_ignored_shortcut_name("notepad++"));

  CHECK(winome::canonical_app_id(L"Microsoft.Terminal!App", L"C:\\a.exe",
                                 L"C:\\a.lnk") == "microsoft.terminal!app");
  CHECK(winome::canonical_app_id(L"", L"C:/Apps/Foo.exe", L"C:\\a.lnk") ==
        "c:\\apps\\foo.exe");

  winome::AppEntry a;
  a.id = "1";
  a.name = "My Terminal";
  a.name_lower = "my terminal";
  a.target_lower = "wt.exe";

  winome::AppEntry b;
  b.id = "2";
  b.name = "Terminal Emulator";
  b.name_lower = "terminal emulator";
  b.target_lower = "term.exe";

  winome::AppEntry c;
  c.id = "3";
  c.name = "Notepad";
  c.name_lower = "notepad";
  c.target_lower = "notepad.exe";

  auto hits = winome::filter_and_sort_apps({a, b, c}, "term");
  CHECK(hits.size() == 2);
  CHECK(hits[0].id == "2"); // prefix beats word match
  CHECK(hits[1].id == "1");

  // Pinning persistence roundtrip.
  winome::set_app_id_pinned("c:/Program Files/App.exe", true);
  CHECK(winome::is_app_id_pinned(winome::get_config().pinned_apps,
                                 "C:\\Program Files\\App.exe"));
  CHECK(!winome::toggle_app_id_pinned("C:\\PROGRAM FILES\\APP.EXE"));
  CHECK(!winome::is_app_id_pinned(winome::get_config().pinned_apps,
                                  "c:\\program files\\app.exe"));

  // LRU texture eviction test.
  winome::app_icon_cache_clear();
  uint32_t px = 0xFFFFFFFFu;
  GBytes *bytes = g_bytes_new(&px, sizeof(px));
  GdkTexture *tex = gdk_memory_texture_new(1, 1, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
                                           bytes, 4);
  g_bytes_unref(bytes);
  size_t cap = winome::app_icon_cache_capacity();
  CHECK(cap >= 512);
  for (size_t i = 0; i < cap + 5; ++i)
    winome::app_icon_cache_store("app-" + std::to_string(i), 64, tex);
  g_object_unref(tex);

  CHECK(winome::app_icon_cache_count() == cap);
  GdkTexture *evicted = winome::app_icon_cache_lookup("app-0", 64);
  CHECK(evicted == nullptr);
  GdkTexture *kept =
      winome::app_icon_cache_lookup("app-" + std::to_string(cap + 4), 64);
  CHECK(kept != nullptr);
  if (kept != nullptr)
    g_object_unref(kept);
  // Canonical icon cache bucket sharing (<=128 -> 128, >128 -> 256).
  {
    GBytes *b2 = g_bytes_new(&px, sizeof(px));
    GdkTexture *t2 = gdk_memory_texture_new(1, 1, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
                                            b2, 4);
    g_bytes_unref(b2);
    winome::app_icon_cache_store("bucket.app", 96, t2);
    GdkTexture *hit = winome::app_icon_cache_lookup("bucket.app", 128);
    CHECK(hit != nullptr);
    if (hit != nullptr)
      g_object_unref(hit);
    GdkTexture *miss = winome::app_icon_cache_lookup("bucket.app", 256);
    CHECK(miss == nullptr);
    g_object_unref(t2);
  }
  winome::app_icon_cache_clear();
  CHECK(winome::app_icon_cache_count() == 0);

  // Straight vs premultiplied RawDecodedIcon materialization + revision tracking.
  uint32_t raw_px[4] = {0x80FFFFFFu, 0x800000FFu, 0xFF00FF00u, 0x00000000u};
  for (bool unpremul : {true, false}) {
    winome::RawDecodedIcon raw;
    raw.id = "raw.test";
    raw.size = 96;
    raw.width = 2;
    raw.height = 2;
    raw.unpremultiplied = unpremul;
    raw.bytes = g_bytes_new(raw_px, sizeof(raw_px));
    GdkTexture *t = winome::app_icon_texture_from_raw(raw);
    CHECK(t != nullptr);
    if (t != nullptr) {
      CHECK(gdk_texture_get_width(t) == 2);
      CHECK(gdk_texture_get_height(t) == 2);
      g_object_unref(t);
    }
    winome::app_icon_raw_clear(raw);
    CHECK(raw.bytes == nullptr);
    CHECK(winome::app_icon_texture_from_raw(raw) == nullptr);
  }
  (void)winome::app_index_get_all();
  CHECK(winome::app_index_revision() >= 1);
}

void test_app_grid_and_running_window_matching() {
  // 1. match_entry_running_windows: AUMID match, multi-PWA isolation, exe fallback, and FrameHost guard.
  winome::AppEntry pwa_mail;
  pwa_mail.id = "msedge.mail.aumid";
  pwa_mail.aumid = L"MSEdge.Mail.AUMID";
  pwa_mail.target_exe = L"C:\\Program Files\\Edge\\msedge_proxy.exe";

  winome::AppEntry desktop_app;
  desktop_app.id = "c:\\tools\\editor.exe";
  desktop_app.target_exe = L"C:\\Tools\\Editor.exe";

  winome::AppEntry uwp_calc;
  uwp_calc.id = "microsoft.windowscalculator_8wekyb3d8bbwe!app";
  uwp_calc.aumid = L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
  uwp_calc.target_exe = L"C:\\Windows\\System32\\ApplicationFrameHost.exe";
  uwp_calc.is_uwp = true;

  winome::RunningWindow w_mail;
  w_mail.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
  w_mail.title = "Mail PWA";
  w_mail.canonical_id = "msedge.mail.aumid";
  w_mail.aumid_norm = "msedge.mail.aumid";
  w_mail.exe_norm = "c:\\program files\\edge\\msedge_proxy.exe";
  w_mail.exe_base_lower = "msedge_proxy.exe";

  winome::RunningWindow w_calendar;
  w_calendar.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1002));
  w_calendar.title = "Calendar PWA";
  w_calendar.canonical_id = "msedge.calendar.aumid";
  w_calendar.aumid_norm = "msedge.calendar.aumid";
  w_calendar.exe_norm = "c:\\program files\\edge\\msedge_proxy.exe";
  w_calendar.exe_base_lower = "msedge_proxy.exe";

  winome::RunningWindow w_editor;
  w_editor.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1003));
  w_editor.title = "Editor";
  w_editor.canonical_id = "c:\\tools\\editor.exe";
  w_editor.exe_norm = "c:\\tools\\editor.exe";
  w_editor.exe_base_lower = "editor.exe";

  winome::RunningWindow w_other_uwp;
  w_other_uwp.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1004));
  w_other_uwp.title = "Photos";
  w_other_uwp.canonical_id = "c:\\windows\\system32\\applicationframehost.exe";
  w_other_uwp.aumid_norm = "";
  w_other_uwp.exe_norm = "c:\\windows\\system32\\applicationframehost.exe";
  w_other_uwp.exe_base_lower = "applicationframehost.exe";

  winome::RunningWindow w_calc;
  w_calc.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1005));
  w_calc.title = "Calculator";
  w_calc.canonical_id = "microsoft.windowscalculator_8wekyb3d8bbwe!app";
  w_calc.aumid_norm = "microsoft.windowscalculator_8wekyb3d8bbwe!app";
  w_calc.exe_norm = "c:\\windows\\system32\\applicationframehost.exe";
  w_calc.exe_base_lower = "applicationframehost.exe";

  std::vector<winome::RunningWindow> windows = {
      w_mail, w_calendar, w_editor, w_other_uwp, w_calc};

  auto mail_hits = winome::match_entry_running_windows(pwa_mail, windows);
  CHECK(mail_hits.size() == 1 && mail_hits[0].title == "Mail PWA");

  auto editor_hits = winome::match_entry_running_windows(desktop_app, windows);
  CHECK(editor_hits.size() == 1 && editor_hits[0].title == "Editor");

  auto calc_hits = winome::match_entry_running_windows(uwp_calc, windows);
  CHECK(calc_hits.size() == 1 && calc_hits[0].title == "Calculator");

  // 2. compute_app_grid_dimensions across desktop and portrait viewports.
  auto d_xl = winome::compute_app_grid_dimensions(1320, 920);
  CHECK(d_xl.cols == 6 && d_xl.rows == 4 && d_xl.icon_size == 96 &&
        d_xl.page_size == 24);

  auto d_md = winome::compute_app_grid_dimensions(1320, 670);
  CHECK(d_md.cols == 6 && d_md.rows == 4 && d_md.icon_size == 80 &&
        d_md.page_size == 24);

  auto d_mid = winome::compute_app_grid_dimensions(1000, 560);
  CHECK(d_mid.cols == 5 && d_mid.rows == 3 && d_mid.icon_size == 96 &&
        d_mid.page_size == 15);

  auto d_port = winome::compute_app_grid_dimensions(500, 760);
  CHECK(d_port.cols == 4 && d_port.rows == 5 && d_port.icon_size == 56 &&
        d_port.page_size == 20);

  // 3. GTK4 AppGrid pagination, running refresh, and disposal lifecycle.
  if (gtk_init_check()) {
    GtkWidget* grid = winome::app_grid_new(nullptr, nullptr, nullptr);
    CHECK(grid != nullptr);
    if (grid != nullptr) {
      g_object_ref_sink(grid);
      CHECK(gtk_widget_get_halign(grid) == GTK_ALIGN_FILL);
      CHECK(gtk_widget_get_valign(grid) == GTK_ALIGN_FILL);
      // App Grid stays unclipped so dragged app ghosts & hovered labels never
      // clip against Dash or Overview siblings (page slides clip inside pager).
      CHECK(gtk_widget_get_overflow(grid) == GTK_OVERFLOW_VISIBLE);
      GtkWidget* drag_root = gtk_fixed_new();
      g_object_ref_sink(drag_root);
      winome::app_grid_set_drag_overlay_root(grid, drag_root);
      winome::app_grid_set_drag_overlay_root(grid, nullptr);
      g_object_unref(drag_root);
      winome::app_grid_set_query(grid, "");
      winome::app_grid_rebuild(grid, 1320, 670);
      winome::app_grid_set_transition_opacity(grid, true, 0.35);
      CHECK(std::abs(gtk_widget_get_opacity(grid) - 0.35) < 0.02);
      winome::app_grid_set_transition_opacity(grid, false, 1.0);
      CHECK(std::abs(gtk_widget_get_opacity(grid) - 1.0) < 0.02);
      winome::app_grid_last_page(grid);
      winome::app_grid_first_page(grid);
      winome::app_grid_next_page(grid);
      winome::app_grid_prev_page(grid);
      winome::app_grid_refresh_running(grid);
      winome::app_grid_close_menu(grid);
      g_object_unref(grid);
    }
  }
}

void test_app_grid_pagination() {
  CHECK(winome::compute_app_grid_page_count(0, 24) == 1);
  CHECK(winome::compute_app_grid_page_count(24, 24) == 1);
  CHECK(winome::compute_app_grid_page_count(25, 24) == 2);

  auto s0 = winome::compute_app_grid_slice(50, -3, 24);
  CHECK(s0.page == 0 && s0.begin == 0 && s0.end == 24 && s0.total_pages == 3);

  auto s_last = winome::compute_app_grid_slice(50, 99, 24);
  CHECK(s_last.page == 2 && s_last.begin == 48 && s_last.end == 50);

  auto d_lg = winome::compute_app_grid_dimensions(1600, 900);
  CHECK(d_lg.cols == 6 && d_lg.rows == 4 && d_lg.page_size == 24);
  auto d_sm = winome::compute_app_grid_dimensions(700, 380);
  CHECK(d_sm.cols == 4 && d_sm.rows == 3 && d_sm.page_size == 12);

  if (gtk_init_check()) {
    GtkWidget* grid = winome::app_grid_new(nullptr, nullptr, nullptr);
    CHECK(grid != nullptr);
    g_object_ref_sink(grid);
    winome::app_grid_set_query(grid, "");
    winome::app_grid_set_query(grid, "win");
    winome::app_grid_set_query(grid, "");
    winome::app_grid_rebuild(grid, 1000, 560);
    // Repeated unchanged rebuild must hit structure cache cleanly.
    winome::app_grid_rebuild(grid, 1000, 560);
    // Guard against GTK4 "min height > natural height" and horizontal/vertical
    // box overflow across desktop (1080p), compact, and HiDPI App Grid budgets.
    struct GridBudget {
      int w;
      int h;
    };
    const GridBudget budgets[] = {
        {1820, 665},
        {1320, 620},
        {1248, 410},
        {928, 280},
    };
    for (const GridBudget& b : budgets) {
      winome::app_grid_rebuild(grid, b.w, b.h);
      int min_w = 0, nat_w = 0, mw_b = -1, nw_b = -1;
      gtk_widget_measure(grid, GTK_ORIENTATION_HORIZONTAL, -1,
                         &min_w, &nat_w, &mw_b, &nw_b);
      CHECK(nat_w >= min_w);
      CHECK(min_w <= b.w);
      CHECK(nat_w <= b.w);

      int min_h = 0, nat_h = 0, mh_b = -1, nh_b = -1;
      gtk_widget_measure(grid, GTK_ORIENTATION_VERTICAL, b.w,
                         &min_h, &nat_h, &mh_b, &nh_b);
      if (min_h > b.h || nat_h > b.h) {
        std::fprintf(stderr,
                     "[diag-grid] budget=%dx%d min_w=%d nat_w=%d min_h=%d nat_h=%d\n",
                     b.w, b.h, min_w, nat_w, min_h, nat_h);
      }
      CHECK(nat_h >= min_h);
      CHECK(min_h <= b.h);
      CHECK(nat_h <= b.h);
    }
    winome::app_grid_rebuild(grid, 1320, 620);
    for (const char* q : {"", "a", "nonexistent_zzzz"}) {
      winome::app_grid_set_query(grid, q);
      int min_h = 0, nat_h = 0, min_b = -1, nat_b = -1;
      gtk_widget_measure(grid, GTK_ORIENTATION_VERTICAL, 1320,
                         &min_h, &nat_h, &min_b, &nat_b);
      CHECK(nat_h >= min_h);
      CHECK(min_h <= 620);
    }
    winome::app_grid_set_query(grid, "");
    winome::app_grid_next_page(grid);
    winome::app_grid_prev_page(grid);
    winome::app_grid_reset_page(grid);
    winome::app_grid_close_menu(grid);
    g_object_unref(grid);
  }
}

void test_app_grid_independent_layout_and_dnd() {
  auto make_app = [](const std::string& id, const std::string& name) {
    winome::AppEntry e;
    e.id = id;
    e.name = name;
    e.name_lower = winome::app_utf8_tolower(name);
    return e;
  };

  std::vector<winome::AppEntry> apps = {
      make_app("app-a", "Alpha"),
      make_app("app-b", "Beta"),
      make_app("app-c", "Charlie"),
      make_app("app-d", "Delta"),
      make_app("app-e", "Echo"),
  };

  // 1. Seed initial independent layout with page_size = 3 -> 2 pages ([a,b,c], [d,e]).
  winome::AppGridLayout layout = winome::seed_app_grid_layout(apps, {}, 3);
  CHECK(layout.pages.size() == 2);
  CHECK(layout.pages[0].size() == 3);
  CHECK(layout.pages[1].size() == 2);
  CHECK(layout.folders.empty());

  // 2. Reconciliation is idempotent when app list is unchanged.
  CHECK(!winome::reconcile_app_grid_layout(&layout, apps, 3));

  // 3. Intra-page reorder: move index 2 -> 0 on page 0.
  CHECK(winome::app_grid_layout_move_slot(&layout, 0, 2, 0, 0, 3));
  CHECK(layout.pages[0][0].id == "app-c");
  CHECK(layout.pages[0][1].id == "app-a");
  CHECK(layout.pages[0][2].id == "app-b");
  // No-op drops return false.
  CHECK(!winome::app_grid_layout_move_slot(&layout, 0, 1, 0, 1, 3));
  CHECK(!winome::app_grid_layout_move_slot(&layout, 0, 1, 0, 2, 3));

  // 4. Cross-page move with overflow cascade: move page 1 idx 0 ("app-d") -> page 0 idx 0.
  // Page 0 overflows its 3rd item ("app-b") onto start of page 1!
  CHECK(winome::app_grid_layout_move_slot(&layout, 1, 0, 0, 0, 3));
  CHECK(layout.pages.size() == 2);
  CHECK(layout.pages[0].size() == 3 && layout.pages[0][0].id == "app-d");
  CHECK(layout.pages[1].size() == 2 && layout.pages[1][0].id == "app-b");

  // 5. Drag onto a new trailing page (page 2).
  CHECK(winome::app_grid_layout_move_slot(&layout, 1, 1, 2, 0, 3));
  CHECK(layout.pages.size() == 3);
  CHECK(layout.pages[2].size() == 1 && layout.pages[2][0].id == "app-e");

  // 6. Create folder by dragging app-e onto app-d -> replaces app-d in-place,
  //    removes app-e from page 2, prunes empty page 2!
  std::string fid;
  CHECK(winome::app_grid_layout_create_folder(&layout, "app-e", "app-d",
                                              "工作工具", &fid));
  CHECK(!fid.empty());
  CHECK(layout.pages.size() == 2);
  CHECK(layout.pages[0][0].is_folder && layout.pages[0][0].id == fid);
  const auto* f0 = winome::app_grid_layout_find_folder(layout, fid);
  CHECK(f0 != nullptr && f0->name == "工作工具" && f0->apps.size() == 2 &&
        f0->apps[0] == "app-d" && f0->apps[1] == "app-e");

  // 7. Add app-b to the folder, reorder inside folder, and rename folder.
  CHECK(winome::app_grid_layout_add_to_folder(&layout, "app-b", fid));
  CHECK(layout.pages.size() == 1); // page 1 emptied and pruned!
  CHECK(winome::app_grid_layout_find_folder(layout, fid)->apps.size() == 3);
  CHECK(winome::app_grid_layout_reorder_in_folder(&layout, fid, 2, 0));
  CHECK(winome::app_grid_layout_find_folder(layout, fid)->apps[0] == "app-b");
  CHECK(!winome::app_grid_layout_rename_folder(&layout, fid, "   "));
  CHECK(winome::app_grid_layout_rename_folder(&layout, fid, "常用 \"办公\""));
  CHECK(winome::app_grid_layout_find_folder(layout, fid)->name ==
        "常用 \"办公\"");

  // 8. Serialize / parse JSON roundtrip + independent disk persistence.
  std::string json = winome::serialize_app_grid_layout(layout);
  winome::AppGridLayout parsed;
  CHECK(winome::parse_app_grid_layout(json, &parsed));
  CHECK(parsed.pages.size() == layout.pages.size());
  CHECK(parsed.folders.size() == 1);
  CHECK(parsed.folders[0].name == "常用 \"办公\"");
  CHECK(parsed.folders[0].apps == layout.folders[0].apps);
  CHECK(winome::save_app_grid_layout(layout));
  winome::AppGridLayout loaded;
  CHECK(winome::load_app_grid_layout(&loaded));
  CHECK(loaded.folders.size() == 1 && loaded.folders[0].name == "常用 \"办公\"");

  // 9. Remove from folder: 3 -> 2 keeps folder; 2 -> 1 dissolves folder in-place!
  CHECK(winome::app_grid_layout_remove_from_folder(&layout, fid, "app-b", -1,
                                                   -1, 3));
  CHECK(winome::app_grid_layout_find_folder(layout, fid) != nullptr);
  CHECK(winome::app_grid_layout_find_folder(layout, fid)->apps.size() == 2);
  CHECK(winome::app_grid_layout_remove_from_folder(&layout, fid, "app-e", -1,
                                                   -1, 3));
  CHECK(winome::app_grid_layout_find_folder(layout, fid) == nullptr);
  int p_d = -1, i_d = -1;
  CHECK(winome::app_grid_layout_find_slot(layout, false, "app-d", &p_d, &i_d));

  // 10. Ungroup folder restores all children in-place and cascades overflow.
  std::string fid2;
  CHECK(winome::app_grid_layout_create_folder(&layout, "app-a", "app-c",
                                              "Temp", &fid2));
  CHECK(winome::app_grid_layout_ungroup_folder(&layout, fid2, 3));
  CHECK(winome::app_grid_layout_find_folder(layout, fid2) == nullptr);
  auto resolved = winome::resolve_app_grid_pages(layout, apps);
  size_t total_resolved = 0;
  for (const auto& pg : resolved)
    total_resolved += pg.size();
  CHECK(total_resolved == apps.size());

  // 11. Reconcile newly installed & uninstalled apps cleanly.
  apps.push_back(make_app("app-f", "Zeta"));
  apps.erase(apps.begin()); // remove app-a
  CHECK(winome::reconcile_app_grid_layout(&layout, apps, 3));
  int p_f = -1, i_f = -1, p_a = -1, i_a = -1;
  CHECK(winome::app_grid_layout_find_slot(layout, false, "app-f", &p_f, &i_f));
  CHECK(!winome::app_grid_layout_find_slot(layout, false, "app-a", &p_a, &i_a));

  // 12. Drag zone classification (app allows OnIcon merge; folder forbids nested folders).
  CHECK(winome::classify_tile_drag_zone(10.0, 100.0, false) ==
        winome::AppGridDragZone::InsertBefore);
  CHECK(winome::classify_tile_drag_zone(50.0, 100.0, false) ==
        winome::AppGridDragZone::OnIcon);
  CHECK(winome::classify_tile_drag_zone(90.0, 100.0, false) ==
        winome::AppGridDragZone::InsertAfter);
  CHECK(winome::classify_tile_drag_zone(40.0, 100.0, true) ==
        winome::AppGridDragZone::InsertBefore);
  CHECK(winome::classify_tile_drag_zone(60.0, 100.0, true) ==
        winome::AppGridDragZone::InsertAfter);

  // 13. Strict Dash <-> AppGrid single-owner partition & parked home memory:
  //     An app can NEVER exist simultaneously in Dash favorites and App Grid
  //     (even across .lnk / .exe / AUMID aliases), and unpinning restores its
  //     remembered page/slot or folder reliably.
  {
    std::vector<winome::AppEntry> p_apps;
    auto mk = [](const char* id, const char* name, const wchar_t* exe,
                 const wchar_t* aumid = L"") {
      winome::AppEntry e;
      e.id = id;
      e.name = name;
      e.name_lower = name;
      e.target_exe = exe;
      e.aumid = aumid;
      return e;
    };
    p_apps.push_back(mk("app-1", "Alpha", L"C:\\Apps\\Alpha.exe", L"Alpha.App!Main"));
    p_apps.push_back(mk("app-2", "Beta", L"C:\\Apps\\Beta.exe"));
    p_apps.push_back(mk("app-3", "Gamma", L"C:\\Apps\\Gamma.exe"));
    p_apps.push_back(mk("app-4", "Delta", L"C:\\Apps\\Delta.exe"));
    p_apps.push_back(mk("app-5", "Epsilon", L"C:\\Apps\\Epsilon.exe"));

    // Multi-key alias matching (.exe / AUMID / canonical id).
    CHECK(winome::app_entry_matches_pin_id(p_apps[0], "c:/apps/alpha.exe"));
    CHECK(winome::app_entry_matches_pin_id(p_apps[0], "alpha.app!main"));
    CHECK(winome::app_entry_matches_pin_id(p_apps[0], "app-1"));
    CHECK(!winome::app_entry_matches_pin_id(p_apps[0], "c:/apps/beta.exe"));

    winome::AppGridLayout pl = winome::seed_app_grid_layout(p_apps, {}, 4);
    // Group app-3 + app-4 + app-5 into a 3-item folder on page 0.
    std::string f3;
    CHECK(winome::app_grid_layout_create_folder(&pl, "app-4", "app-3", "Work", &f3));
    CHECK(winome::app_grid_layout_add_to_folder(&pl, "app-5", f3));

    // Pin app-1 (using its .exe alias!) and app-4 (inside 3-item folder).
    const std::vector<std::string> pinned = {"C:/Apps/Alpha.exe", "app-4"};
    CHECK(winome::reconcile_app_grid_layout(&pl, p_apps, 4, pinned));
    // Neither app-1 nor app-4 may remain in pages or folders.
    int dummy_p = -1, dummy_i = -1;
    CHECK(!winome::app_grid_layout_find_slot(pl, false, "app-1", &dummy_p, &dummy_i));
    auto* work_f = winome::app_grid_layout_find_folder(pl, f3);
    CHECK(work_f != nullptr && work_f->apps.size() == 2);
    CHECK(std::find(work_f->apps.begin(), work_f->apps.end(), "app-4") ==
          work_f->apps.end());
    // Both must be parked with remembered home coordinates.
    CHECK(pl.parked.size() == 2);

    // JSON roundtrip preserves parked homes cleanly.
    const std::string pjson = winome::serialize_app_grid_layout(pl);
    winome::AppGridLayout pl_rt;
    CHECK(winome::parse_app_grid_layout(pjson, &pl_rt));
    CHECK(pl_rt.parked.size() == 2);

    // Defense-in-depth projection also strips pinned apps even if layout wasn't
    // reconciled yet.
    auto proj = winome::resolve_app_grid_pages(pl_rt, p_apps, {"app-2"});
    for (const auto& pg : proj) {
      for (const auto& it : pg) {
        CHECK(it.id != "app-1" && it.id != "app-2" && it.id != "app-4");
      }
    }

    // Pin app-5 as well -> folder "Work" now has only 1 unpinned app (app-3),
    // so it dissolves cleanly into standalone app-3 (no 1-app folder).
    const std::vector<std::string> pinned3 = {"C:/Apps/Alpha.exe", "app-4", "app-5"};
    CHECK(winome::reconcile_app_grid_layout(&pl_rt, p_apps, 4, pinned3));
    CHECK(winome::app_grid_layout_find_folder(pl_rt, f3) == nullptr);
    CHECK(winome::app_grid_layout_find_slot(pl_rt, false, "app-3", &dummy_p, &dummy_i));

    // Unpin app-1 -> restores right back to page 0, slot 0 (its original home!).
    const std::vector<std::string> pinned2 = {"app-4", "app-5"};
    CHECK(winome::reconcile_app_grid_layout(&pl_rt, p_apps, 4, pinned2));
    int p1 = -1, i1 = -1;
    CHECK(winome::app_grid_layout_find_slot(pl_rt, false, "app-1", &p1, &i1));
    CHECK(p1 == 0 && i1 == 0);

    // Unpin app-4 from 3-app folder (tested on pl where folder f3 still exists):
    // restores directly back inside folder f3!
    CHECK(winome::reconcile_app_grid_layout(&pl, p_apps, 4, {"C:/Apps/Alpha.exe"}));
    auto* work_restored = winome::app_grid_layout_find_folder(pl, f3);
    CHECK(work_restored != nullptr && work_restored->apps.size() == 3);
    CHECK(std::find(work_restored->apps.begin(), work_restored->apps.end(), "app-4") !=
          work_restored->apps.end());

    // Dragging pinned app-1 from Dash directly onto slot 1 of App Grid places
    // it at exact drop slot and clears its parked home without duplicates.
    CHECK(winome::app_grid_layout_insert_external_app(&pl, "app-1", 0, 1, 4));
    int ep = -1, ei = -1;
    CHECK(winome::app_grid_layout_find_slot(pl, false, "app-1", &ep, &ei));
    CHECK(ep == 0 && ei == 1);
    CHECK(pl.parked.empty());
  }
}

void test_dash_favorites_and_thumbs_summary() {
  int pinned_cnt = 0;
  auto order = winome::build_dash_item_order(
      {"C:/Apps/Foo.exe", "Bar.App!Main"},
      {"bar.app!main", "c:\\apps\\foo.exe", "c:\\apps\\baz.exe"},
      &pinned_cnt);
  CHECK(pinned_cnt == 2);
  CHECK(order.size() == 3);
  CHECK(order[0] == "c:\\apps\\foo.exe");
  CHECK(order[1] == "bar.app!main");
  CHECK(order[2] == "c:\\apps\\baz.exe");

  // Dash drag-and-drop favorite reorder & insertion helpers (dash.js parity).
  {
    const std::vector<std::string> base = {
        "C:/Apps/A.exe", "C:/Apps/B.exe", "C:/Apps/C.exe"};
    // Move A (idx 0) after B (slot 2 -> final index 1).
    auto moved_fwd = winome::apply_dash_favorite_drop(base, "c:\\apps\\a.exe", 2);
    CHECK(moved_fwd.size() == 3);
    CHECK(moved_fwd[0] == "c:\\apps\\b.exe");
    CHECK(moved_fwd[1] == "c:\\apps\\a.exe");
    CHECK(moved_fwd[2] == "c:\\apps\\c.exe");

    // Move C (idx 2) to front (slot 0).
    auto moved_back = winome::apply_dash_favorite_drop(base, "C:/Apps/C.exe", 0);
    CHECK(moved_back.size() == 3);
    CHECK(moved_back[0] == "c:\\apps\\c.exe");
    CHECK(moved_back[1] == "c:\\apps\\a.exe");
    CHECK(moved_back[2] == "c:\\apps\\b.exe");

    // Pin new unpinned app D at middle slot 1.
    auto inserted = winome::apply_dash_favorite_drop(base, "C:/Apps/D.exe", 1);
    CHECK(inserted.size() == 4);
    CHECK(inserted[0] == "c:\\apps\\a.exe");
    CHECK(inserted[1] == "c:\\apps\\d.exe");
    CHECK(inserted[2] == "c:\\apps\\b.exe");
    CHECK(inserted[3] == "c:\\apps\\c.exe");

    // Slot hit-testing from horizontal tile centers.
    const std::vector<double> centers = {50.0, 120.0, 190.0};
    CHECK(winome::dash_drop_slot_for_x(10.0, 3, centers) == 0);
    CHECK(winome::dash_drop_slot_for_x(80.0, 3, centers) == 1);
    CHECK(winome::dash_drop_slot_for_x(150.0, 3, centers) == 2);
    CHECK(winome::dash_drop_slot_for_x(250.0, 3, centers) == 3);
    CHECK(winome::dash_drop_slot_for_x(100.0, 0, {}) == 0);
  }

  auto t_idle = winome::compute_thumbs_summary(1, true, false);
  CHECK(!t_idle.visible);

  auto t_drag = winome::compute_thumbs_summary(1, true, true);
  CHECK(t_drag.visible && t_drag.desktop_pills == 1 && !t_drag.has_add_pill);

  auto t_multi = winome::compute_thumbs_summary(2, true, false);
  CHECK(t_multi.visible && t_multi.desktop_pills == 2 && !t_multi.has_add_pill);

  // GNOME dynamic workspaces (windowManager.js WorkspaceTracker._checkWorkspaces):
  // 1) Startup with 1 workspace -> 2 workspaces ([W1, Empty W2])
  auto dw_one_empty = winome::compute_dynamic_workspace_plan({0});
  CHECK(dw_one_empty.append_count == 1 && dw_one_empty.remove_indices.empty() &&
        dw_one_empty.final_count == 2);

  auto dw_one_full = winome::compute_dynamic_workspace_plan({3});
  CHECK(dw_one_full.append_count == 1 && dw_one_full.remove_indices.empty() &&
        dw_one_full.final_count == 2);

  // 2) Workspace 2 has window -> create Workspace 3 ([W1, W2, Empty W3])
  auto dw_two_full = winome::compute_dynamic_workspace_plan({3, 1});
  CHECK(dw_two_full.append_count == 1 && dw_two_full.remove_indices.empty() &&
        dw_two_full.final_count == 3);

  // 3) Workspace 2 has no windows & Workspace 3 has no windows -> Workspace 3 disappears ([W1, Empty W2])
  auto dw_w2_empty_w3_empty = winome::compute_dynamic_workspace_plan({3, 0, 0});
  CHECK(dw_w2_empty_w3_empty.append_count == 0 &&
        dw_w2_empty_w3_empty.remove_indices.size() == 1 &&
        dw_w2_empty_w3_empty.remove_indices[0] == 2 &&
        dw_w2_empty_w3_empty.final_count == 2);

  // 4) Workspace 2 has no windows, but Workspace 3 has windows -> Workspace 2 disappears ([W1, W2(old W3), Empty W3])
  auto dw_w2_empty_w3_full = winome::compute_dynamic_workspace_plan({3, 0, 2});
  CHECK(dw_w2_empty_w3_full.append_count == 1 &&
        dw_w2_empty_w3_full.remove_indices.size() == 1 &&
        dw_w2_empty_w3_full.remove_indices[0] == 1 &&
        dw_w2_empty_w3_full.final_count == 3);

  auto dw_w2_empty_w3_full_w4_empty = winome::compute_dynamic_workspace_plan({3, 0, 2, 0});
  CHECK(dw_w2_empty_w3_full_w4_empty.append_count == 0 &&
        dw_w2_empty_w3_full_w4_empty.remove_indices.size() == 1 &&
        dw_w2_empty_w3_full_w4_empty.remove_indices[0] == 1 &&
        dw_w2_empty_w3_full_w4_empty.final_count == 3);
}

void test_st_engine_theme_metrics() {
  const char* candidates[] = {
    "../src/theme/gnome-shell-dark.css",
    "../../src/theme/gnome-shell-dark.css",
    "src/theme/gnome-shell-dark.css",
  };
  const char* css_path = nullptr;
  for (const char* p : candidates) {
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
      css_path = p;
      break;
    }
  }
  CHECK(css_path != nullptr);
  if (!css_path)
    return;

  winome::StEngine engine;
  CHECK(engine.load_stylesheet(css_path));

  auto check_len = [&](const char* id, const char* cls, const char* prop,
                       double expected) {
    winome::StEngine::Node node(engine, nullptr, id, cls, "");
    double v = -1.0;
    CHECK(node.lookup_length(prop, &v));
    CHECK(std::abs(v - expected) < 0.5);
  };

  check_len("panel", "", "height", 32.0);
  check_len("", "quick-settings-grid", "spacing-rows", 12.0);
  check_len("", "quick-settings-grid", "spacing-columns", 12.0);
  check_len("", "slider", "-barlevel-height", 4.0);
  check_len("", "window-close", "width", 32.0);
  check_len("", "window-close", "height", 32.0);
  check_len("", "workspace-switcher", "spacing", 12.0);

  {
    winome::StEngine::Node node(engine, nullptr, "", "popup-menu-content", "");
    std::string color;
    CHECK(node.lookup_color("background-color", &color));
    CHECK(color == "#36363a");
  }

  // Upstream GNOME 42+ panel popovers float without a BoxPointer arrow triangle:
  // .popup-menu-boxpointer only provides -arrow-rise spacing (no fill/border/base).
  {
    winome::StEngine::Node bp(engine, nullptr, "", "popup-menu-boxpointer", "");
    double rise = -1.0;
    CHECK(bp.lookup_length("-arrow-rise", &rise));
    CHECK(std::abs(rise - 6.0) < 0.5);
    std::string arrow_bg;
    double arrow_bw = -1.0;
    CHECK(!bp.lookup_color("-arrow-background-color", &arrow_bg));
    CHECK(!bp.lookup_length("-arrow-border-width", &arrow_bw));
  }
}

void test_perf_metrics_and_isolated_fontmap() {
  winome::FrameTimeTracker tracker(20000);
  tracker.record_frame_time_us(1000000);
  tracker.record_frame_time_us(1016000);  // 16ms
  tracker.record_frame_time_us(1032000);  // 16ms
  tracker.record_frame_time_us(1062000);  // 30ms -> dropped
  tracker.record_frame_time_us(1500000);  // gap >250ms -> ignored
  tracker.record_frame_time_us(1510000);  // 10ms
  auto fstats = tracker.snapshot();
  CHECK(fstats.frames == 4);
  CHECK(fstats.dropped_frames == 1);
  CHECK(fstats.max_frame_ms >= 29.5 && fstats.max_frame_ms <= 30.5);

  // Refresh-rate sanitization & adaptive frame budget calibration (60Hz..360Hz).
  CHECK(winome::sanitize_refresh_rate_hz(0.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(-120.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(10.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(2000.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(std::numeric_limits<double>::quiet_NaN()) == 60.0);
  CHECK(winome::resolve_effective_refresh_hz(144.0, 60.0) == 144.0);
  CHECK(winome::resolve_effective_refresh_hz(0.0, 120.0) == 120.0);
  CHECK(winome::resolve_effective_refresh_hz(0.0, 0.0) == 60.0);

  const auto b60 = winome::compute_frame_budget_for_refresh_hz(60.0);
  CHECK(b60.frame_budget_us == 16667);
  CHECK(b60.drop_threshold_us == 20000);
  const auto b75 = winome::compute_frame_budget_for_refresh_hz(75.0);
  CHECK(b75.frame_budget_us == 13333);
  CHECK(b75.drop_threshold_us == 16000);
  const auto b120 = winome::compute_frame_budget_for_refresh_hz(120.0);
  CHECK(b120.frame_budget_us == 8333);
  CHECK(b120.drop_threshold_us == 10000);
  const auto b144 = winome::compute_frame_budget_for_refresh_hz(144.0);
  CHECK(b144.frame_budget_us == 6944);
  CHECK(b144.drop_threshold_us == 8333);
  const auto b165 = winome::compute_frame_budget_for_refresh_hz(165.0);
  CHECK(b165.frame_budget_us == 6061);
  CHECK(b165.drop_threshold_us == 7273);
  const auto b240 = winome::compute_frame_budget_for_refresh_hz(240.0);
  CHECK(b240.frame_budget_us == 4167);
  CHECK(b240.drop_threshold_us == 5167);
  CHECK(b240.drop_threshold_us < b240.frame_budget_us * 2);
  const auto b360 = winome::compute_frame_budget_for_refresh_hz(360.0);
  CHECK(b360.frame_budget_us == 2778);
  CHECK(b360.drop_threshold_us == 3778);
  CHECK(b360.drop_threshold_us < b360.frame_budget_us * 2);

  // Synthetic 120Hz stream: a 16.6ms hitch (1 missed VSync) must be caught as
  // dropped even though it was below the legacy 20ms hardcoded threshold.
  {
    auto t120 = winome::FrameTimeTracker::for_refresh_rate_hz(120.0);
    t120.record_frame_time_us(1000000);
    t120.record_frame_time_us(1008333);  // 8.33ms ok
    t120.record_frame_time_us(1017800);  // 9.47ms ok (<10ms)
    t120.record_frame_time_us(1034400);  // 16.60ms -> dropped @ 120Hz!
    const auto s120 = t120.snapshot();
    CHECK(s120.frames == 3);
    CHECK(s120.dropped_frames == 1);
    CHECK(s120.target_refresh_hz == 120.0);
    CHECK(s120.drop_threshold_ms >= 9.95 && s120.drop_threshold_ms <= 10.05);
  }

  // Synthetic 144Hz & 240Hz streams + mixed-Hz multi-monitor topology diff.
  {
    auto t144 = winome::FrameTimeTracker::for_refresh_rate_hz(144.0);
    t144.record_frame_time_us(2000000);
    t144.record_frame_time_us(2006944);  // 6.94ms ok
    t144.record_frame_time_us(2020833);  // 13.89ms -> dropped @ 144Hz
    const auto s144 = t144.snapshot();
    CHECK(s144.frames == 2);
    CHECK(s144.dropped_frames == 1);
    CHECK(s144.target_refresh_hz == 144.0);

    auto t240 = winome::FrameTimeTracker::for_refresh_rate_hz(240.0);
    t240.record_frame_time_us(3000000);
    t240.record_frame_time_us(3004200);  // 4.20ms ok
    t240.record_frame_time_us(3009000);  // 4.80ms ok (within 5.17ms jitter headroom)
    t240.record_frame_time_us(3017400);  // 8.40ms -> dropped @ 240Hz
    const auto s240 = t240.snapshot();
    CHECK(s240.frames == 3);
    CHECK(s240.dropped_frames == 1);

    // Refresh-rate change on an otherwise unchanged monitor breaks topology equality.
    std::vector<winome::MonitorDescriptor> topo_a(2);
    topo_a[0].is_primary = true;
    topo_a[0].dpi_x = 120;
    topo_a[0].dpi_y = 120;
    topo_a[0].refresh_hz = 60.0;
    topo_a[0].monitor_rect = RECT{0, 0, 2560, 1440};
    topo_a[1].is_primary = false;
    topo_a[1].dpi_x = 96;
    topo_a[1].dpi_y = 96;
    topo_a[1].refresh_hz = 60.0;
    topo_a[1].monitor_rect = RECT{2560, 0, 4480, 1080};
    auto topo_b = topo_a;
    CHECK(winome::same_monitor_topology(topo_a, topo_b));
    topo_b[0].refresh_hz = 144.0;
    CHECK(!winome::same_monitor_topology(topo_a, topo_b));

    const double live_hz = winome::monitor_manager_refresh_rate_hz(nullptr);
    CHECK(live_hz >= 24.0 && live_hz <= 1000.0);
  }

  winome::capability_set(winome::SubsystemId::Wlan, winome::CapabilityState::Active, "test-wlan");
  winome::capability_record_failure(winome::SubsystemId::SysTray, "fail-1", 2);
  CHECK(winome::capability_get(winome::SubsystemId::SysTray).state ==
        winome::CapabilityState::Degraded);
  winome::capability_record_failure(winome::SubsystemId::SysTray, "fail-2", 2);
  CHECK(winome::capability_get(winome::SubsystemId::SysTray).state ==
        winome::CapabilityState::Tripped);

  // Verify overview_init phase spelling and expanded startup breakdowns.
  winome::perf_record_phase_ms("overview_init", 42.5);
  winome::perf_record_phase_ms("theming", 3.25);
  winome::perf_record_phase_ms("plugins", 18.0);
  winome::perf_record_phase_ms("recovery", 1.5);
  winome::perf_record_phase_ms("activate", 95.0);
  const auto st = winome::perf_get_startup_timings();
  CHECK(st.overview_init_ms >= 42.4 && st.overview_init_ms <= 42.6);
  CHECK(st.theming_ms >= 3.2 && st.theming_ms <= 3.3);
  CHECK(st.plugins_ms >= 17.9 && st.plugins_ms <= 18.1);
  CHECK(st.recovery_ms >= 1.4 && st.recovery_ms <= 1.6);
  CHECK(st.gtk_activate_ms >= 94.9 && st.gtk_activate_ms <= 95.1);

  auto mem = winome::perf_sample_process_telemetry();
  CHECK(mem.private_bytes > 0);
  CHECK(mem.working_set_bytes > 0);

  // Verify isolated Fontconfig map (`libwinome-fonts`) defaults to Windows
  // native typography (`system`), supports live switching to GNOME 48+
  // `Adwaita Sans` (`adwaita`, 2 bundled variable TTFs), and resolves Latin +
  // CJK + Monospace without missing glyphs.
  {
    CHECK(winome::fonts::parse_font_profile("system") ==
          winome::fonts::FontProfile::System);
    CHECK(winome::fonts::parse_font_profile("adwaita") ==
          winome::fonts::FontProfile::Adwaita);
    CHECK(winome::fonts::parse_font_profile("gnome48") ==
          winome::fonts::FontProfile::Adwaita);
    CHECK(winome::fonts::parse_font_profile("unknown") ==
          winome::fonts::FontProfile::System);

    const std::string xml_sys = winome::fonts::build_isolated_fontconfig_xml(
        "C:\\Temp\\fc&cache", winome::fonts::FontProfile::System);
    CHECK(xml_sys.find("<cachedir>C:\\Temp\\fc&amp;cache</cachedir>") !=
          std::string::npos);
    CHECK(xml_sys.find("<family>Microsoft YaHei UI</family>") !=
          std::string::npos);
    CHECK(xml_sys.find("<family>monospace</family>") != std::string::npos);
    CHECK(xml_sys.find("<dir>") == std::string::npos);

    const std::string xml_adw = winome::fonts::build_isolated_fontconfig_xml(
        "C:\\Temp\\fc", winome::fonts::FontProfile::Adwaita);
    CHECK(xml_adw.find("<family>Adwaita Sans</family>") != std::string::npos);
    CHECK(xml_adw.find("<dir>") == std::string::npos);

    CHECK(winome::fonts::should_skip_materialized_font(12345, 12345));
    CHECK(!winome::fonts::should_skip_materialized_font(12344, 12345));
    CHECK(!winome::fonts::should_skip_materialized_font(0, 0));
    CHECK(winome::fonts::is_pure_ascii_path("C:\\Users\\Public\\.winome-cache"));
    CHECK(!winome::fonts::is_pure_ascii_path("C:\\Users\\\xE5\xBE\xA1\\WINOME"));
    CHECK(!winome::fonts::is_pure_ascii_path(""));
  }

  PangoFontMap* fmap = winome::bundled_font_map();
  CHECK(fmap != nullptr);
  const winome::fonts::FontInitStats font_stats = winome::fonts::get_stats();
  CHECK(font_stats.initialized);
  CHECK(font_stats.isolated_mode);
  CHECK(font_stats.profile == winome::fonts::FontProfile::System);
  CHECK(font_stats.bundled_files_loaded == 0);
  CHECK(font_stats.total_files_loaded >= 4);
  CHECK(font_stats.fontset_entries > 0 && font_stats.fontset_entries <= 64);

  // Live switch to GNOME 48+ Adwaita Sans and verify 2 bundled variable fonts
  // load cleanly, then switch back to System default.
  CHECK(winome::fonts::set_font_profile(winome::fonts::FontProfile::Adwaita));
  const winome::fonts::FontInitStats adw_stats = winome::fonts::get_stats();
  CHECK(adw_stats.isolated_mode);
  CHECK(adw_stats.profile == winome::fonts::FontProfile::Adwaita);
  CHECK(adw_stats.bundled_files_loaded == 2);
  CHECK(adw_stats.fontset_entries > 0 && adw_stats.fontset_entries <= 64);
  CHECK(winome::fonts::set_font_profile(winome::fonts::FontProfile::System));
  if (fmap != nullptr) {
    PangoContext* pctx = pango_font_map_create_context(fmap);
    CHECK(pctx != nullptr);
    if (pctx != nullptr) {
      PangoLayout* layout = pango_layout_new(pctx);
      PangoFontDescription* desc =
          pango_font_description_from_string("Cantarell, Sans 11");
      pango_layout_set_font_description(layout, desc);
      pango_layout_set_text(
          layout, "Activities 概览 繁體中文 設定 Quick Settings 12:34", -1);
      CHECK(pango_layout_get_unknown_glyphs_count(layout) == 0);
      pango_font_description_free(desc);
      g_object_unref(layout);
      g_object_unref(pctx);
    }
  }

  // Cross-process concurrency & shared cache test: spawn two standalone
  // `winome-font-probe.exe` processes simultaneously pointing at one fresh
  // shared directory to verify atomic TTF materialization + zero shell coupling.
  {
    wchar_t exe_buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    std::wstring exe_dir(exe_buf, n);
    const size_t sep = exe_dir.find_last_of(L"\\/");
    if (sep != std::wstring::npos)
      exe_dir.resize(sep);
    const std::wstring probe_exe = exe_dir + L"\\winome-font-probe.exe";
    if (GetFileAttributesW(probe_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
      wchar_t tmp_root[MAX_PATH] = {};
      GetTempPathW(MAX_PATH, tmp_root);
      const std::wstring shared_dir =
          std::wstring(tmp_root) + L"winome-font-shared-" +
          std::to_wstring(GetCurrentProcessId());
      CreateDirectoryW(shared_dir.c_str(), nullptr);

      auto spawn_probe = [&](const std::wstring& err_path) -> HANDLE {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE err_file = CreateFileW(
            err_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                    OPEN_EXISTING, 0, nullptr);
        HANDLE nul_out = CreateFileW(L"NUL", GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                     OPEN_EXISTING, 0, nullptr);

        std::wstring cmd = L"\"" + probe_exe + L"\" --profile adwaita --data-dir \"" +
                           shared_dir + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        bool inherit = false;
        if (err_file != INVALID_HANDLE_VALUE &&
            nul_in != INVALID_HANDLE_VALUE &&
            nul_out != INVALID_HANDLE_VALUE) {
          si.dwFlags = STARTF_USESTDHANDLES;
          si.hStdInput = nul_in;
          si.hStdOutput = nul_out;
          si.hStdError = err_file;
          inherit = true;
        }
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr,
                                 inherit ? TRUE : FALSE, CREATE_NO_WINDOW,
                                 nullptr, nullptr, &si, &pi);
        if (err_file != INVALID_HANDLE_VALUE) CloseHandle(err_file);
        if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (nul_out != INVALID_HANDLE_VALUE) CloseHandle(nul_out);
        if (!ok) {
          return nullptr;
        }
        CloseHandle(pi.hThread);
        return pi.hProcess;
      };

      const std::wstring err1_path = shared_dir + L"\\probe1.err";
      const std::wstring err2_path = shared_dir + L"\\probe2.err";
      HANDLE p1 = spawn_probe(err1_path);
      HANDLE p2 = spawn_probe(err2_path);
      CHECK(p1 != nullptr && p2 != nullptr);
      if (p1 != nullptr && p2 != nullptr) {
        HANDLE procs[2] = {p1, p2};
        CHECK(WaitForMultipleObjects(2, procs, TRUE, 15000) == WAIT_OBJECT_0);
        DWORD ec1 = 99, ec2 = 99;
        const bool ok1 = GetExitCodeProcess(p1, &ec1) != FALSE && ec1 == 0;
        const bool ok2 = GetExitCodeProcess(p2, &ec2) != FALSE && ec2 == 0;
        auto dump_probe_err = [](const char* tag, DWORD ec,
                                 const std::wstring& path) {
          std::fprintf(stderr, "font-probe %s exited with code %lu\n", tag,
                       static_cast<unsigned long>(ec));
          HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
          if (f != INVALID_HANDLE_VALUE) {
            char buf[2048];
            DWORD got = 0;
            if (ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
              buf[got] = '\0';
              std::fprintf(stderr, "font-probe %s stderr:\n%s\n", tag, buf);
            }
            CloseHandle(f);
          }
        };
        if (!ok1) dump_probe_err("p1", ec1, err1_path);
        if (!ok2) dump_probe_err("p2", ec2, err2_path);
        CHECK(ok1);
        CHECK(ok2);
      }
      if (p1 != nullptr) CloseHandle(p1);
      if (p2 != nullptr) CloseHandle(p2);
      DeleteFileW(err1_path.c_str());
      DeleteFileW(err2_path.c_str());

      // Verify shared cache subdirectories were created cleanly.
      const std::wstring fonts_sub = shared_dir + L"\\fonts";
      const std::wstring fc_sub = shared_dir + L"\\fontconfig-cache";
      CHECK(GetFileAttributesW(fonts_sub.c_str()) != INVALID_FILE_ATTRIBUTES);
      CHECK(GetFileAttributesW(fc_sub.c_str()) != INVALID_FILE_ATTRIBUTES);

      // Clean up temporary directory files.
      auto wipe_dir = [](const std::wstring& d) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
          do {
            if (std::wcscmp(fd.cFileName, L".") != 0 &&
                std::wcscmp(fd.cFileName, L"..") != 0) {
              DeleteFileW((d + L"\\" + fd.cFileName).c_str());
            }
          } while (FindNextFileW(h, &fd));
          FindClose(h);
        }
        RemoveDirectoryW(d.c_str());
      };
      wipe_dir(fonts_sub);
      wipe_dir(fc_sub);
      RemoveDirectoryW(shared_dir.c_str());
    }
  }
}

void test_hot_corner_hit_test() {
  const RECT primary{0, 0, 1920, 1080};
  CHECK(winome::hot_corner_hit_test(0, 0, primary, 5));
  CHECK(winome::hot_corner_hit_test(5, 5, primary, 5));
  CHECK(!winome::hot_corner_hit_test(6, 0, primary, 5));
  CHECK(!winome::hot_corner_hit_test(0, 6, primary, 5));
  CHECK(!winome::hot_corner_hit_test(-1, 0, primary, 5));

  // Secondary monitor positioned left of primary still hits its own top-left.
  const RECT left_mon{-1920, 0, 0, 1080};
  CHECK(winome::hot_corner_hit_test(-1920, 0, left_mon, 5));
  CHECK(winome::hot_corner_hit_test(-1915, 5, left_mon, 5));
  CHECK(!winome::hot_corner_hit_test(-1914, 0, left_mon, 5));
  CHECK(!winome::hot_corner_hit_test(0, 0, left_mon, 5));

  const RECT invalid{10, 10, 10, 20};
  CHECK(!winome::hot_corner_hit_test(10, 10, invalid, 5));
  CHECK(!winome::hot_corner_hit_test(0, 0, primary, -1));
}

void test_end_session_formatting() {
  CHECK(winome::end_session_format_title(winome::EndSessionAction::Restart, false) ==
        "Restart");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::PowerOff, false) ==
        "Power Off");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::LogOut, false) ==
        "Log Out");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::Restart, true) ==
        "重启");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::PowerOff, true) ==
        "关机");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::LogOut, true) ==
        "注销");

  CHECK(winome::end_session_confirm_label(winome::EndSessionAction::PowerOff, false) ==
        "Power Off");

  const std::string en_60 = winome::end_session_format_description(
      winome::EndSessionAction::PowerOff, 60, false);
  CHECK(en_60.find("60 seconds.") != std::string::npos);

  const std::string en_1 = winome::end_session_format_description(
      winome::EndSessionAction::Restart, 1, false);
  CHECK(en_1.find("1 second.") != std::string::npos);

  const std::string en_neg = winome::end_session_format_description(
      winome::EndSessionAction::LogOut, -5, false);
  CHECK(en_neg.find("0 seconds.") != std::string::npos);

  const std::string zh_desc = winome::end_session_format_description(
      winome::EndSessionAction::PowerOff, 12, true);
  CHECK(zh_desc.find("12 秒") != std::string::npos);

  // Upstream endSessionDialog.js _roundSecondsToInterval (10s steps, 1s under 10s).
  CHECK(winome::end_session_round_seconds(60, 60, 10) == 60);
  CHECK(winome::end_session_round_seconds(60, 59, 10) == 60);
  CHECK(winome::end_session_round_seconds(60, 51, 10) == 60);
  CHECK(winome::end_session_round_seconds(60, 50, 10) == 50);
  CHECK(winome::end_session_round_seconds(60, 41, 10) == 50);
  CHECK(winome::end_session_round_seconds(60, 11, 10) == 20);
  CHECK(winome::end_session_round_seconds(60, 10, 10) == 10);
  CHECK(winome::end_session_round_seconds(60, 9, 10) == 9);
  CHECK(winome::end_session_round_seconds(60, 1, 10) == 1);
  CHECK(winome::end_session_round_seconds(60, 0, 10) == 0);

  // User-aware Log Out title & description + Restart Alt Boot Options label.
  CHECK(winome::end_session_format_title_for_user(
            winome::EndSessionAction::LogOut, "Alice", false) ==
        "Log Out Alice");
  CHECK(winome::end_session_format_title_for_user(
            winome::EndSessionAction::LogOut, "Alice", true) ==
        "注销 Alice");
  CHECK(winome::end_session_format_title_for_user(
            winome::EndSessionAction::PowerOff, "Alice", false) ==
        "Power Off");
  CHECK(winome::end_session_format_description_for_user(
            winome::EndSessionAction::LogOut, "Alice", 50, false) ==
        "Alice will be logged out automatically in 50 seconds.");
  CHECK(winome::end_session_format_description_for_user(
            winome::EndSessionAction::LogOut, "Alice", 1, false) ==
        "Alice will be logged out automatically in 1 second.");
  CHECK(winome::end_session_format_description_for_user(
            winome::EndSessionAction::LogOut, "Alice", 30, true) ==
        "Alice 将在 30 秒后自动注销。");
  CHECK(winome::end_session_alt_confirm_label(
            winome::EndSessionAction::Restart, false) == "Boot Options");
  CHECK(winome::end_session_alt_confirm_label(
            winome::EndSessionAction::Restart, true) == "启动选项");
  CHECK(winome::end_session_alt_confirm_label(
            winome::EndSessionAction::PowerOff, false).empty());
}

void test_window_theming_hwnd_filter() {
  CHECK(winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, 0, false, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, 0, true, true));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_CHILD | WS_CAPTION, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"#32768", WS_POPUP | WS_CAPTION, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Shell_TrayWnd", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"WINOME_Panel", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"gdkSurfaceToplevel", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      nullptr, WS_OVERLAPPEDWINDOW, 0, true, false));
}

struct IpcTestSink {
  int ov_open = 0;
  int ov_close = 0;
  int ov_toggle = 0;
  int ov_grid = 0;
  int cfg_reload = 0;
  int switch_arg = -1;
  int quit_calls = 0;
  bool is_open = false;
  std::string settings_page;
  std::string notify_title;
  std::string notify_body;
  std::string notify_app;
};

IpcTestSink g_ipc_sink;

void test_ipc_dispatch_and_named_pipe_roundtrip() {
  g_ipc_sink = IpcTestSink{};
  g_ipc_sink.is_open = true;

  winome::IpcCallbacks cbs{};
  cbs.overview_open = +[]() { ++g_ipc_sink.ov_open; };
  cbs.overview_close = +[]() { ++g_ipc_sink.ov_close; };
  cbs.overview_toggle = +[]() { ++g_ipc_sink.ov_toggle; };
  cbs.overview_app_grid = +[]() { ++g_ipc_sink.ov_grid; };
  cbs.overview_is_open = +[]() { return g_ipc_sink.is_open; };
  cbs.settings_open = +[](const std::string& p) { g_ipc_sink.settings_page = p; };
  cbs.config_reload = +[]() { ++g_ipc_sink.cfg_reload; };
  cbs.desktop_switch = +[](int idx) {
    g_ipc_sink.switch_arg = idx;
    return idx >= 0 && idx < 4;
  };
  cbs.desktop_list = +[]() -> std::vector<winome::vd::DesktopInfo> {
    return {{0, GUID{}}, {1, GUID{}}};
  };
  cbs.desktop_active = +[]() { return 1; };
  cbs.notify = +[](const std::string& t, const std::string& b, const std::string& a) {
    g_ipc_sink.notify_title = t;
    g_ipc_sink.notify_body = b;
    g_ipc_sink.notify_app = a;
  };
  cbs.quit = +[]() { ++g_ipc_sink.quit_calls; };

  const std::string ping = winome::ipc_dispatch_request_json("{\"cmd\":\"ping\"}", cbs);
  CHECK(ping.find("\"ok\":true") != std::string::npos);
  CHECK(ping.find("\"pong\":true") != std::string::npos);
  CHECK(ping.find(std::string("\"version\":\"") + WINOME_VERSION + "\"") != std::string::npos);
  const std::string ver_str(WINOME_VERSION);
  CHECK(!ver_str.empty());
  CHECK(ver_str.find('\n') == std::string::npos &&
        ver_str.find('\r') == std::string::npos);

  const std::string st = winome::ipc_dispatch_request_json("{\"cmd\":\"status\"}", cbs);
  CHECK(st.find("\"ok\":true") != std::string::npos);
  CHECK(st.find(std::string("\"version\":\"") + WINOME_VERSION + "\"") != std::string::npos);
  CHECK(st.find("\"overview_open\":true") != std::string::npos);
  CHECK(st.find("\"capabilities\":[") != std::string::npos);
  CHECK(st.find("\"telemetry\":{") != std::string::npos);
  CHECK(st.find("\"startup\":{") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.open\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.close\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.toggle\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.app_grid\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.ov_open == 1 && g_ipc_sink.ov_close == 1 &&
        g_ipc_sink.ov_toggle == 1 && g_ipc_sink.ov_grid == 1);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"settings.open\",\"page\":\"diagnostics\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.settings_page == "diagnostics");

  const std::string cfg_get = winome::ipc_dispatch_request_json("{\"cmd\":\"config.get\"}", cbs);
  CHECK(cfg_get.find("\"ok\":true") != std::string::npos);
  CHECK(cfg_get.find("\"end_session_confirm\"") != std::string::npos);
  CHECK(cfg_get.find("\"overview_window_blacklist\"") != std::string::npos);
  CHECK(cfg_get.find('\n') == std::string::npos);
  CHECK(cfg_get.find('\r') == std::string::npos);
  {
    const std::string compact = winome::serialize_config(winome::get_config(), false);
    CHECK(compact.find('\n') == std::string::npos);
    winome::WinomeConfig reparsed;
    CHECK(winome::parse_config(compact, &reparsed));
  }
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"config.reload\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.cfg_reload == 1);

  const std::string dlist = winome::ipc_dispatch_request_json("{\"cmd\":\"desktop.list\"}", cbs);
  CHECK(dlist.find("\"count\":2") != std::string::npos);
  CHECK(dlist.find("\"active\":1") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"desktop.switch\",\"index\":2}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.switch_arg == 2);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"desktop.switch\",\"index\":-1}", cbs)
            .find("\"ok\":false") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"notify\",\"title\":\"Hi\",\"body\":\"World\",\"app\":\"CLI\"}",
            cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.notify_title == "Hi");
  CHECK(g_ipc_sink.notify_body == "World");
  CHECK(g_ipc_sink.notify_app == "CLI");
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"notify\"}", cbs)
            .find("\"ok\":false") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json("not json", cbs)
            .find("\"ok\":false") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"nonexistent\"}", cbs)
            .find("\"unknown command\"") != std::string::npos);

  // Exercise live Named Pipe server + rapid back-to-back client roundtrips
  // on a per-PID pipe name so unit tests do not collide with a live desktop shell.
  const std::wstring test_ipc_pipe =
      L"\\\\.\\pipe\\WINOME_Shell_IPC_test_" + std::to_wstring(GetCurrentProcessId());
  SetEnvironmentVariableW(L"WINOME_IPC_PIPE_NAME", test_ipc_pipe.c_str());
  CHECK(winome::ipc_server_start(cbs));
  std::string pipe_reply;
  CHECK(winome::ipc_query_running_shell("{\"cmd\":\"ping\"}", &pipe_reply, 1000));
  CHECK(pipe_reply.find("\"pong\":true") != std::string::npos);

  for (int i = 0; i < 5; ++i) {
    std::string pipe_status;
    CHECK(winome::ipc_query_running_shell("{\"cmd\":\"status\"}", &pipe_status, 1000));
    CHECK(pipe_status.find("\"capabilities\":[") != std::string::npos);
  }
  winome::ipc_server_stop();
  SetEnvironmentVariableW(L"WINOME_IPC_PIPE_NAME", nullptr);
}

void test_vd_vtable_profiles_and_cache_trim() {
  const auto p23 = winome::vd::vtable_slots_for_build(22621);
  CHECK(p23.can_manage_desktops);

  const auto p24 = winome::vd::vtable_slots_for_build(26100);
  CHECK(p24.can_manage_desktops);

  const auto p_old = winome::vd::vtable_slots_for_build(19045);
  CHECK(!p_old.can_manage_desktops);

  int cb_hits = 0;
  winome::vd::DesktopChangedCallback dummy_cb = [](int, int, void* ud) {
    ++(*static_cast<int*>(ud));
  };
  winome::vd::add_change_listener(dummy_cb, &cb_hits);
  winome::vd::remove_change_listener(dummy_cb, &cb_hits);

  // Ensure cache trimming handles zero/bounds safely when cache is empty.
  winome::app_icon_cache_trim(16);
  winome::app_icon_cache_trim(0);
  winome::app_icon_cache_clear();
}

void test_crash_recovery_snapshot_and_state() {
  // Config safe mode + developer_mode + disabled_plugins serialization check.
  CHECK(!winome::is_safe_mode());
  winome::set_safe_mode(true);
  CHECK(winome::is_safe_mode());
  winome::set_safe_mode(false);
  CHECK(!winome::is_safe_mode());

  winome::WinomeConfig cfg;
  cfg.developer_mode = true;
  cfg.disabled_plugins = {"com.example.cpu", "sample-weather"};
  const std::string cjson = winome::serialize_config(cfg);
  winome::WinomeConfig cback;
  CHECK(winome::parse_config(cjson, &cback));
  CHECK(cback.developer_mode == true);
  CHECK(cback.disabled_plugins == cfg.disabled_plugins);

  // Versioned JSON recovery snapshot roundtrip.
  winome::RecoverySnapshot snap;
  snap.valid = true;
  snap.taskbar_state = 1;  // ABS_AUTOHIDE
  snap.primary_work = RECT{0, 0, 2560, 1400};
  const std::string sraw = winome::serialize_recovery_snapshot(snap);
  winome::RecoverySnapshot sout;
  CHECK(winome::parse_recovery_snapshot(sraw, &sout));
  CHECK(sout.valid);
  CHECK(sout.taskbar_state == 1);
  CHECK(sout.primary_work.right == 2560 && sout.primary_work.bottom == 1400);

  // Legacy raw 16-byte RECT backward compatibility.
  RECT legacy_rc{10, 20, 1920, 1040};
  std::string legacy_raw(reinterpret_cast<const char*>(&legacy_rc),
                         sizeof(legacy_rc));
  winome::RecoverySnapshot lout;
  CHECK(winome::parse_recovery_snapshot(legacy_raw, &lout));
  CHECK(lout.valid);
  CHECK(lout.primary_work.left == 10 && lout.primary_work.bottom == 1040);

  // Invalid recovery payload cleanly rejected.
  winome::RecoverySnapshot bad_snap;
  CHECK(!winome::parse_recovery_snapshot("corrupt", &bad_snap));

  // CrashState roundtrip & emergency raw writer + log tail reader.
  winome::CrashState cs;
  cs.reason = "CRT Fatal Signal (22)";
  cs.exit_code = 150;
  cs.pid = 4321;
  cs.timestamp_utc = "2026-11-16T13:10:00Z";
  cs.minidump_path = "C:\\Users\\Test\\crashes\\dump.dmp";
  cs.log_tail = "line1\nline2\n";
  cs.taskbar_restored = true;
  cs.safe_mode = true;
  const std::string cs_json = winome::serialize_crash_state(cs);
  winome::CrashState cs_out;
  CHECK(winome::parse_crash_state(cs_json, &cs_out));
  CHECK(cs_out.reason == cs.reason);
  CHECK(cs_out.exit_code == 150);
  CHECK(cs_out.pid == 4321);
  CHECK(cs_out.taskbar_restored);
  CHECK(cs_out.safe_mode);

  wchar_t tmp_dir[MAX_PATH] = {};
  if (GetTempPathW(MAX_PATH, tmp_dir) > 0) {
    const std::wstring crash_file = std::wstring(tmp_dir) + L"winome_test_crash.json";
    winome::write_crash_state_emergency_file(
        crash_file.c_str(), "Win32 Unhandled Exception \"0xC0000005\"",
        0xC0000005u, 9999u, "C:\\dumps\\test.dmp", true);
    HANDLE h = CreateFileW(crash_file.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
      char buf[2048] = {};
      DWORD got = 0;
      CHECK(ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr));
      CloseHandle(h);
      winome::CrashState em;
      CHECK(winome::parse_crash_state(std::string(buf, got), &em));
      CHECK(em.exit_code == 0xC0000005u);
      CHECK(em.pid == 9999u);
      CHECK(em.safe_mode);
      CHECK(em.minidump_path == "C:\\dumps\\test.dmp");
    }
    DeleteFileW(crash_file.c_str());

    const std::wstring log_file = std::wstring(tmp_dir) + L"winome_test_tail.log";
    HANDLE lf = CreateFileW(log_file.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lf != INVALID_HANDLE_VALUE) {
      std::string lines;
      for (int i = 0; i < 40; ++i)
        lines += "entry line " + std::to_string(i) + "\n";
      DWORD w = 0;
      WriteFile(lf, lines.data(), static_cast<DWORD>(lines.size()), &w, nullptr);
      CloseHandle(lf);
      const std::string tail = winome::read_log_tail_utf8(log_file, 120);
      CHECK(!tail.empty());
      CHECK(tail.find("entry line 39") != std::string::npos);
      CHECK(tail.find("entry line 0\n") == std::string::npos);
      DeleteFileW(log_file.c_str());
    }
  }
}

void test_debug_runtime_ipc_sddl_and_ctl() {
  // Verify log ring buffer capture, filtering, and seq monotonicity.
  winome::debug_clear_logs();
  const uint64_t base_seq = winome::debug_latest_log_seq();
  winome::debug_append_log(nullptr, "[vd] snapshot changed count=3");
  winome::debug_append_log("perf", "frame time 4.2ms");
  winome::debug_append_log("ipc", "ping handled");
  CHECK(winome::debug_latest_log_seq() == base_seq + 3);
  CHECK(winome::debug_extract_log_tag("[vd] hello") == "vd");
  CHECK(winome::debug_extract_log_tag("plain message") == "misc");

  // Verify timestamp prefixing and consecutive duplicate folding in LogRepeatFolder.
  {
    winome::LogRepeatFolder folder;
    std::vector<std::string> out;
    const std::string ts = "[2026-11-21 23:15:00.000] ";
    CHECK(!winome::LogRepeatFolder::has_existing_timestamp("[workarea] applied"));
    CHECK(winome::LogRepeatFolder::has_existing_timestamp(ts + "[workarea] applied"));
    CHECK(winome::LogRepeatFolder::has_existing_timestamp(
        "(winome.exe:123): Gtk-WARNING **: 02:49:56.424: msg"));

    folder.push("[workarea] applied", ts, &out);
    folder.push("[workarea] applied", ts, &out);
    folder.push("[workarea] applied", ts, &out);
    CHECK(out.size() == 1);
    CHECK(out[0] == ts + "[workarea] applied");

    folder.push("[ov] hide", ts, &out);
    CHECK(out.size() == 3);
    CHECK(out[1] == ts + "[log] previous line repeated 2 times");
    CHECK(out[2] == ts + "[ov] hide");

    folder.flush(ts, &out);
    CHECK(out.size() == 3);

    // Reaching kMaxFoldStreak emits a rolling summary automatically.
    folder.push("spam", ts, &out);
    for (size_t i = 0; i < winome::LogRepeatFolder::kMaxFoldStreak; ++i)
      folder.push("spam", ts, &out);
    CHECK(out.back() ==
          ts + "[log] previous line repeated " +
              std::to_string(winome::LogRepeatFolder::kMaxFoldStreak) + " times");
  }

  const auto vd_logs = winome::debug_get_logs_since(base_seq, "vd", 10);
  CHECK(vd_logs.size() == 1);
  CHECK(vd_logs[0].tag == "vd");
  const auto all_logs = winome::debug_get_logs_since(base_seq, "all", 10);
  CHECK(all_logs.size() == 3);

  // Verify debug flags and IPC commands for runtime control & fault injection.
  CHECK(winome::debug_set_flag_by_name("ipc_trace", true));
  CHECK(!winome::debug_set_flag_by_name("nonexistent_flag", true));
  CHECK(winome::debug_get_flags().ipc_trace);
  winome::debug_set_flag_by_name("ipc_trace", false);

  winome::IpcCallbacks cbs{};
  // Hardened: debug.flags.set & subsystem.trip require developer_mode=true.
  {
    auto cfg_off = winome::get_config();
    cfg_off.developer_mode = false;
    winome::update_config(cfg_off);
  }
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"debug.flags.get\"}", cbs)
            .find("\"zorder_trace\"") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"debug.flags.set\",\"name\":\"zorder_trace\",\"value\":true}", cbs)
            .find("\"ok\":false") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"subsystem.trip\",\"name\":\"SysTray\"}", cbs)
            .find("\"ok\":false") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":true}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::get_config().developer_mode);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"debug.flags.set\",\"name\":\"zorder_trace\",\"value\":true}", cbs)
            .find("\"zorder_trace\":true") != std::string::npos);
  CHECK(winome::debug_get_flags().zorder_trace);
  winome::debug_set_flag_by_name("zorder_trace", false);

  const std::string tail_resp = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"logs.tail\",\"tag\":\"perf\",\"count\":5}", cbs);
  CHECK(tail_resp.find("frame time 4.2ms") != std::string::npos);
  CHECK(tail_resp.find("snapshot changed") == std::string::npos);

  const std::string trip_resp = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"subsystem.trip\",\"name\":\"SysTray\"}", cbs);
  CHECK(trip_resp.find("\"state\":\"tripped\"") != std::string::npos);
  const std::string rec_resp = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"subsystem.recover\",\"name\":\"SysTray\"}", cbs);
  CHECK(rec_resp.find("\"state\":\"active\"") != std::string::npos);

  // When developer_mode == false and no callback overrides, looking_glass.open refuses cleanly.
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"looking_glass.open\"}", cbs)
            .find("\"ok\":false") != std::string::npos);

  // Verify SDDL string for current-user + Medium IL pipe access.
  const std::wstring sddl = winome::ipc_build_user_pipe_sddl(L"S-1-5-21-1000-2000-3000-1001");
  CHECK(sddl.find(L"(A;;GA;;;S-1-5-21-1000-2000-3000-1001)") != std::wstring::npos);
  CHECK(sddl.find(L"S:(ML;;NW;;;ME)") != std::wstring::npos);

  // Verify winome-ctl CLI-to-JSON translation.
  std::string req;
  std::string err;
  CHECK(winome::ctl::ctl_build_request_json({"ping"}, &req, &err));
  CHECK(req == "{\"cmd\":\"ping\"}");
  CHECK(winome::ctl::ctl_build_request_json({"overview", "grid"}, &req, &err));
  CHECK(req == "{\"cmd\":\"overview.app_grid\"}");
  CHECK(winome::ctl::ctl_build_request_json({"desktop", "switch", "2"}, &req, &err));
  CHECK(req.find("\"desktop.switch\"") != std::string::npos &&
        req.find("\"index\":2") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"flags", "set", "ipc_trace", "on"}, &req, &err));
  CHECK(req.find("\"debug.flags.set\"") != std::string::npos &&
        req.find("\"value\":true") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"subsystem", "trip", "Wlan"}, &req, &err));
  CHECK(req.find("\"subsystem.trip\"") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"plugins", "restart", "demo"}, &req, &err));
  CHECK(req.find("\"plugin.restart\"") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"run", "notepad.exe", "a.txt"}, &req, &err));
  CHECK(req.find("\"run.exec\"") != std::string::npos &&
        req.find("notepad.exe a.txt") != std::string::npos);
  CHECK(!winome::ctl::ctl_build_request_json({"nonexistent"}, &req, &err));
}

void test_run_dialog_helpers() {
  winome::RunCommandParts parts;
  CHECK(winome::split_run_command("notepad.exe C:\\temp\\foo.txt", &parts));
  CHECK(parts.executable == "notepad.exe");
  CHECK(parts.arguments == "C:\\temp\\foo.txt");

  CHECK(winome::split_run_command(
      "  \"C:\\Program Files\\My App\\app.exe\" --arg 1  ", &parts));
  CHECK(parts.executable == "C:\\Program Files\\My App\\app.exe");
  CHECK(parts.arguments == "--arg 1");

  CHECK(winome::split_run_command("ms-settings:display", &parts));
  CHECK(parts.executable == "ms-settings:display");
  CHECK(parts.arguments.empty());
  CHECK(!winome::split_run_command("   ", &parts));

  // Shell control/recovery commands (r / rt / debugexit / quit / restart /
  // reload / settings) are always unlocked regardless of developer_mode;
  // only Looking Glass (`lg`) remains gated on developer_mode == true.
  CHECK(winome::classify_run_internal_command("lg", false) ==
        winome::RunInternalAction::None);
  CHECK(winome::classify_run_internal_command("rt", false) ==
        winome::RunInternalAction::ReloadTheme);
  CHECK(winome::classify_run_internal_command("r", false) ==
        winome::RunInternalAction::RestartShell);
  CHECK(winome::classify_run_internal_command("debugexit", false) ==
        winome::RunInternalAction::DebugExit);

  CHECK(winome::classify_run_internal_command("lg", true) ==
        winome::RunInternalAction::OpenLookingGlass);
  CHECK(winome::classify_run_internal_command("rt", true) ==
        winome::RunInternalAction::ReloadTheme);
  CHECK(winome::classify_run_internal_command("r", true) ==
        winome::RunInternalAction::RestartShell);
  CHECK(winome::classify_run_internal_command("debugexit", true) ==
        winome::RunInternalAction::DebugExit);

  // Isolated out-of-process Alt+F2 helper CLI arg builder.
  CHECK(winome::build_run_dialog_helper_args(4242, true, false) ==
        L"--run-dialog --shell-pid 4242 --open");
  CHECK(winome::build_run_dialog_helper_args(4242, false, true) ==
        L"--run-dialog --shell-pid 4242 --safe-mode");

  // History deduplication & max cap.
  std::vector<std::string> hist;
  hist = winome::run_history_add_item(std::move(hist), "cmd", 3);
  hist = winome::run_history_add_item(std::move(hist), "notepad", 3);
  hist = winome::run_history_add_item(std::move(hist), "calc", 3);
  hist = winome::run_history_add_item(std::move(hist), "cmd", 3);
  CHECK(hist.size() == 3);
  CHECK(hist[0] == "notepad" && hist[2] == "cmd");
  hist = winome::run_history_add_item(std::move(hist), "mspaint", 3);
  CHECK(hist.size() == 3);
  CHECK(hist[0] == "calc" && hist[2] == "mspaint");

  // Prefix common completion.
  CHECK(winome::run_complete_prefix(
            "note", {"notepad.exe", "notepad++.exe"}) == "pad");
  CHECK(winome::run_complete_prefix(
            "calc", {"notepad.exe", "calc.exe"}) == ".exe");
  CHECK(winome::run_complete_prefix("zzz", {"notepad.exe"}).empty());

  // Internal command dispatch executes clean callback when developer_mode == true.
  winome::WinomeConfig prev_cfg = winome::get_config();
  winome::WinomeConfig dev_cfg = prev_cfg;
  dev_cfg.developer_mode = true;
  winome::update_config(dev_cfg);

  static bool s_lg_opened = false;
  static bool s_theme_reloaded = false;
  s_lg_opened = false;
  s_theme_reloaded = false;
  winome::RunDialogCallbacks rcbs{};
  rcbs.open_looking_glass = +[]() {
    s_lg_opened = true;
    return true;
  };
  rcbs.reload_theme = +[]() {
    s_theme_reloaded = true;
    return true;
  };
  std::string err;
  CHECK(winome::execute_run_command_string("lg", false, rcbs, &err));
  CHECK(s_lg_opened);
  CHECK(winome::execute_run_command_string("rt", false, rcbs, &err));
  CHECK(s_theme_reloaded);

  winome::update_config(prev_cfg);
}

void test_plugin_host_and_real_child_process() {
  // 1. Manifest parsing & capability validation.
  {
    winome::PluginManifest m;
    std::string err;
    const std::string valid_json =
        "{\"id\":\"sysmon\",\"name\":\"Sys \\u4e2d\","
        "\"version\":\"1.2.3\",\"exec\":\"python.exe\","
        "\"args\":[\"-u\",\"run.py\"],"
        "\"capabilities\":[\"topbar\",\"desktop.read\"],"
        "\"max_memory_mb\":2048,\"enabled\":true}";
    CHECK(winome::parse_plugin_manifest(valid_json, L"C:\\plugins\\sysmon", &m, &err));
    CHECK(m.id == "sysmon");
    CHECK(m.name == "Sys \xE4\xB8\xAD");
    CHECK(m.version == "1.2.3");
    CHECK(m.exec == "python.exe");
    CHECK(m.args.size() == 2 && m.args[0] == "-u" && m.args[1] == "run.py");
    CHECK(m.max_memory_mb == 1024);  // clamped [8, 1024]
    CHECK(winome::plugin_has_capability(m, "topbar"));
    CHECK(winome::plugin_has_capability(m, "desktop.read"));
    CHECK(!winome::plugin_has_capability(m, "notify"));

    winome::PluginManifest bad;
    CHECK(!winome::parse_plugin_manifest("{\"id\":\"../evil\",\"exec\":\"a.exe\"}",
                                         L"C:\\p", &bad, &err));
    CHECK(!winome::parse_plugin_manifest("{\"id\":\"ok\",\"exec\":\"..\\\\evil.exe\"}",
                                         L"C:\\p", &bad, &err));
  }

  // 2. Rate limiter & crash-loop circuit breaker.
  {
    winome::PluginRateLimiter rl(30, 1000);
    for (int i = 0; i < 30; ++i)
      CHECK(rl.allow(1000 + i));
    CHECK(!rl.allow(1500));
    CHECK(rl.dropped_count() == 1);
    CHECK(rl.allow(2000));

    winome::PluginCrashTracker ct(3, 60000);
    CHECK(!ct.record_crash(1000));
    CHECK(!ct.record_crash(2000));
    // First two expired outside 60s window at t=70000.
    CHECK(!ct.record_crash(70000));
    CHECK(!ct.record_crash(71000));
    CHECK(ct.record_crash(72000));
  }

  // 3. Real child-process lifecycle, Win32 Job Object, JSON stdio, ACL & breaker.
  wchar_t mod_buf[MAX_PATH] = {};
  DWORD mod_len = GetModuleFileNameW(nullptr, mod_buf, MAX_PATH);
  CHECK(mod_len > 0 && mod_len < MAX_PATH);
  std::wstring exe_dir(mod_buf);
  size_t slash = exe_dir.find_last_of(L"\\/");
  exe_dir = (slash == std::wstring::npos) ? L"." : exe_dir.substr(0, slash);
  const std::wstring mock_exe = exe_dir + L"\\winome-mock-plugin.exe";
  CHECK(GetFileAttributesW(mock_exe.c_str()) != INVALID_FILE_ATTRIBUTES);

  int u8_len = WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                                   nullptr, 0, nullptr, nullptr);
  std::string mock_utf8(static_cast<size_t>(std::max(0, u8_len - 1)), '\0');
  WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                      &mock_utf8[0], u8_len, nullptr, nullptr);
  std::string mock_json_path;
  for (char c : mock_utf8) {
    if (c == '\\') mock_json_path += "\\\\";
    else mock_json_path.push_back(c);
  }

  wchar_t tmp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp);
  const std::wstring pdir =
      std::wstring(tmp) + L"winome_plugins_test_" + std::to_wstring(GetCurrentProcessId());
  const std::wstring good_dir = pdir + L"\\good";
  const std::wstring crash_dir = pdir + L"\\crasher";
  CreateDirectoryW(pdir.c_str(), nullptr);
  CreateDirectoryW(good_dir.c_str(), nullptr);
  CreateDirectoryW(crash_dir.c_str(), nullptr);

  auto write_text_file = [](const std::wstring& path, const std::string& content) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      DWORD wr = 0;
      WriteFile(f, content.data(), static_cast<DWORD>(content.size()), &wr, nullptr);
      CloseHandle(f);
    }
  };

  // Note: "good" intentionally lacks "notify" capability.
  write_text_file(
      good_dir + L"\\manifest.json",
      "{\"id\":\"good\",\"name\":\"Good Plugin\",\"version\":\"1.0.0\","
      "\"exec\":\"" + mock_json_path + "\",\"args\":[\"normal\"],"
      "\"capabilities\":[\"topbar\",\"quicksettings\",\"desktop.read\"],"
      "\"max_memory_mb\":64,\"enabled\":true}");
  write_text_file(
      crash_dir + L"\\manifest.json",
      "{\"id\":\"crasher\",\"name\":\"Crasher Plugin\",\"version\":\"0.1.0\","
      "\"exec\":\"" + mock_json_path + "\",\"args\":[\"crash\"],"
      "\"capabilities\":[\"topbar\"],\"max_memory_mb\":64,\"enabled\":true}");

  SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", pdir.c_str());

  static std::string s_tb_text;
  static int s_tb_removed = 0;
  static std::string s_qs_sub;
  static bool s_qs_active = false;
  static int s_qs_removed = 0;
  static std::vector<std::string> s_notify_titles;
  s_tb_text.clear();
  s_tb_removed = 0;
  s_qs_sub.clear();
  s_qs_active = false;
  s_qs_removed = 0;
  s_notify_titles.clear();

  winome::debug_clear_logs();
  winome::PluginHostCallbacks cbs{};
  cbs.topbar_upsert = +[](const winome::PluginTopBarSpec& spec) {
    if (spec.key == "good:cpu")
      s_tb_text = spec.text;
  };
  cbs.topbar_remove = +[](const std::string& pid, const std::string& key) {
    if (pid == "good" && key == "good:cpu")
      ++s_tb_removed;
  };
  cbs.quicktoggle_upsert = +[](const winome::PluginQuickToggleSpec& spec) {
    if (spec.key == "good:turbo") {
      s_qs_sub = spec.subtitle;
      s_qs_active = spec.active;
    }
  };
  cbs.quicktoggle_remove = +[](const std::string& pid, const std::string& key) {
    if (pid == "good" && key == "good:turbo")
      ++s_qs_removed;
  };
  cbs.notify = +[](const std::string& title, const std::string&, const std::string&) {
    s_notify_titles.push_back(title);
  };

  auto pump_until = [](auto pred, int max_ms) -> bool {
    const ULONGLONG t0 = GetTickCount64();
    while (!pred()) {
      while (g_main_context_pending(nullptr))
        g_main_context_iteration(nullptr, FALSE);
      if (pred())
        return true;
      if (GetTickCount64() - t0 >= static_cast<ULONGLONG>(max_ms))
        return false;
      Sleep(15);
    }
    return true;
  };

  winome::plugin_host_init(cbs);

  // Wait for good plugin startup & UI slots (\u4e2d decoded to UTF-8).
  CHECK(pump_until([&]() {
    return s_tb_text == "42%\xE4\xB8\xAD" && s_qs_active && s_qs_sub == "On";
  }, 3000));

  // Wait briefly for crasher to hit 3 crashes in 60s -> Tripped circuit breaker & idle notify.
  CHECK(pump_until([&]() {
    const std::string lj = winome::plugin_host_list_json();
    return lj.find("\"id\":\"crasher\"") != std::string::npos &&
           lj.find("\"state\":\"Tripped\"") != std::string::npos &&
           !s_notify_titles.empty();
  }, 6000));

  // Capability denial: "Denied" from good MUST NOT trigger notify callback, while
  // breaker tripped notification SHOULD appear.
  bool saw_denied = false;
  bool saw_tripped_notify = false;
  for (const auto& t : s_notify_titles) {
    if (t == "Denied") saw_denied = true;
    if (t.find("Tripped") != std::string::npos ||
        t.find("\xE7\x86\x94\xE6\x96\xAD") != std::string::npos) {
      saw_tripped_notify = true;
    }
  }
  CHECK(!saw_denied);
  CHECK(saw_tripped_notify);

  // Bidirectional events: click TopBar, toggle QuickSettings, notify desktop change.
  winome::plugin_host_emit_topbar_click("good", "cpu");
  CHECK(pump_until([&]() { return s_tb_text == "CLICKED"; }, 2000));

  winome::plugin_host_emit_quicktoggle("good", "turbo", false);
  CHECK(pump_until([&]() { return !s_qs_active && s_qs_sub == "Off"; }, 2000));

  winome::plugin_host_emit_desktop_changed(3, 1);
  CHECK(pump_until([&]() {
    for (const auto& e : winome::debug_get_logs_since(0, "plugin:good", 200)) {
      if (e.tag == "plugin:good" &&
          e.text.find("mock saw desktop.changed") != std::string::npos) {
        return true;
      }
    }
    return false;
  }, 2000));

  std::string err;
  CHECK(winome::plugin_host_action("ping", "good", &err));

  // Verify stderr forwarding and capability denial logged under plugin:good.
  bool saw_stderr = false;
  bool saw_cap_log = false;
  for (const auto& e : winome::debug_get_logs_since(0, "plugin:good", 200)) {
    if (e.tag == "plugin:good") {
      if (e.text.find("mock stderr hello") != std::string::npos) saw_stderr = true;
      if (e.text.find("capability denied") != std::string::npos) saw_cap_log = true;
    }
  }
  CHECK(saw_stderr);
  CHECK(saw_cap_log);

  // Verify disable clears UI slots and persists disabled_plugins, enable restores.
  CHECK(winome::plugin_host_action("disable", "good", &err));
  CHECK(pump_until([&]() { return s_tb_removed >= 1 && s_qs_removed >= 1; }, 2000));
  const auto dis_list = winome::get_config().disabled_plugins;
  CHECK(std::find(dis_list.begin(), dis_list.end(), "good") != dis_list.end());

  s_tb_text.clear();
  CHECK(winome::plugin_host_action("enable", "good", &err));
  CHECK(pump_until([&]() { return s_tb_text == "42%\xE4\xB8\xAD"; }, 3000));

  winome::plugin_host_shutdown();

  // Cleanup temp manifests & restore clean config state.
  winome::WinomeConfig clean_cfg = winome::get_config();
  clean_cfg.disabled_plugins.clear();
  winome::update_config(clean_cfg);
  SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", nullptr);
  DeleteFileW((good_dir + L"\\manifest.json").c_str());
  DeleteFileW((crash_dir + L"\\manifest.json").c_str());
  RemoveDirectoryW(good_dir.c_str());
  RemoveDirectoryW(crash_dir.c_str());
  RemoveDirectoryW(pdir.c_str());
}

void test_vd_async_and_breaker_recovery() {
  winome::vd::pin_window_async(nullptr);
  winome::capability_set(winome::SubsystemId::VirtualDesktop,
                         winome::CapabilityState::Tripped, "simulated stall");
  winome::vd::reset_circuit_breaker();
  const auto snap = winome::capability_snapshot_all();
  bool found_active = false;
  for (const auto& c : snap) {
    if (c.id == winome::SubsystemId::VirtualDesktop &&
        c.state == winome::CapabilityState::Active) {
      found_active = true;
    }
  }
  CHECK(found_active);

  // VdReconnectPolicy: exponential backoff on transient Explorer COM failures,
  // clean reset on recovery / TaskbarCreated.
  winome::vd::VdReconnectPolicy policy;
  CHECK(policy.can_attempt(1000));
  CHECK(policy.record_failure(1000) == 2000);
  CHECK(!policy.can_attempt(2999));
  CHECK(policy.can_attempt(3000));
  CHECK(policy.record_failure(3000) == 5000);
  CHECK(policy.record_failure(8000) == 15000);
  CHECK(policy.record_failure(23000) == 30000);
  CHECK(policy.record_failure(53000) == 30000);
  policy.record_success();
  CHECK(policy.ever_succeeded && policy.consecutive_failures == 0);
  CHECK(policy.can_attempt(0));
  CHECK(policy.record_failure(60000) == 2000);
  policy.reset_backoff();
  CHECK(policy.can_attempt(60001));

  // Brightness hardware absence should not report Degraded on desktop monitors.
  (void)winome::has_brightness_control();
  CHECK(winome::capability_get(winome::SubsystemId::Brightness).state ==
        winome::CapabilityState::Active);
}

void test_start_menu_pinned_layout_and_folder_sync() {
  // Decrypted start2.bin schema (`pinType: 2`, `name`, `items`, `W~`, `P~`).
  const std::string start2_json =
      R"({"pinnedList":[)"
      R"({"id":"W~Chrome","pinnedBy":32},)"
      R"({"id":"{b9bc0040-0cf1-40c0-8484-db793af3f4cf}","pinnedBy":4,"pinType":2,"name":"\u7231","items":[{"id":"P~Microsoft.WindowsCalculator_8wekyb3d8bbwe!App","pinnedBy":4},{"id":"W~steam://rungameid/1279610","pinnedBy":4}]},)"
      R"({"id":"W~C:\\Tools\\Clip.exe","pinnedBy":4}"
      R"(]})";
  const auto s2_pins = winome::parse_windows_start_layout_json(start2_json);
  CHECK(s2_pins.size() == 3);
  CHECK(s2_pins[0].kind == winome::StartMenuPinnedItem::Kind::DesktopAppId);
  CHECK(s2_pins[0].value == "Chrome");
  CHECK(s2_pins[1].kind == winome::StartMenuPinnedItem::Kind::Folder);
  CHECK(s2_pins[1].value == "\xE7\x88\xB1");
  CHECK(s2_pins[1].children.size() == 2);
  CHECK(s2_pins[1].children[0].kind == winome::StartMenuPinnedItem::Kind::PackagedApp);
  CHECK(s2_pins[1].children[1].value == "steam://rungameid/1279610");

  winome::AppEntry chrome;
  chrome.id = "chrome.exe";
  chrome.name = "Google Chrome";
  chrome.name_lower = "google chrome";
  chrome.aumid = L"Chrome";

  winome::AppEntry uwp_calc;
  uwp_calc.id = "microsoft.windowscalculator_8wekyb3d8bbwe!app";
  uwp_calc.name = "Calculator";
  uwp_calc.name_lower = "calculator";
  uwp_calc.aumid = L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
  uwp_calc.is_uwp = true;

  winome::AppEntry wallpaper;
  wallpaper.id = "wallpaper.url";
  wallpaper.name = "Wallpaper Engine";
  wallpaper.name_lower = "wallpaper engine";
  wallpaper.launch_url = "steam://rungameid/1279610";
  wallpaper.folder_name = "Steam";

  winome::AppEntry clip_exe;
  clip_exe.id = "clip-id";
  clip_exe.name = "Clip";
  clip_exe.name_lower = "clip";
  clip_exe.target_exe = L"C:\\Tools\\Clip.exe";

  const auto s2_grid = winome::build_app_grid_items(
      {chrome, uwp_calc, wallpaper, clip_exe}, s2_pins, "");
  CHECK(s2_grid.size() == 3);
  CHECK(s2_grid[0].kind == winome::AppGridItemKind::App);
  CHECK(s2_grid[0].id == "chrome.exe");
  CHECK(s2_grid[1].kind == winome::AppGridItemKind::Folder);
  CHECK(s2_grid[1].title == "\xE7\x88\xB1");
  CHECK(s2_grid[1].children.size() == 2);
  CHECK(s2_grid[2].id == "clip-id");

  // Binary header prefix + escaped UTF-8/Unicode JSON payload + Win11 folder.
  const std::string sample =
      std::string("\x01\x02\x00\x00", 4) +
      R"({"pinnedList":[)"
      R"({"desktopAppLink":"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\VSCode.lnk"},)"
      R"({"folderName":"\u5de5\u5177","folderItems":[{"packagedAppId":"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"},{"desktopAppLink":"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\Sub\\Clip.lnk"}]},)"
      R"({"secondaryTile":{"appUserModelId":"Custom.SecTile!App"}})"
      R"(]})";

  const auto pins = winome::parse_windows_start_layout_json(sample);
  CHECK(pins.size() == 3);
  CHECK(pins[0].kind == winome::StartMenuPinnedItem::Kind::DesktopLink);
  CHECK(pins[0].value.find("VSCode.lnk") != std::string::npos);
  CHECK(pins[1].kind == winome::StartMenuPinnedItem::Kind::Folder);
  CHECK(pins[1].value == "\xE5\xB7\xA5\xE5\x85\xB7");
  CHECK(pins[1].children.size() == 2);
  CHECK(pins[2].kind == winome::StartMenuPinnedItem::Kind::PackagedApp);
  CHECK(pins[2].value == "Custom.SecTile!App");

  // Resolve real expanded APPDATA path to match desktopAppLink accurately.
  wchar_t appdata[MAX_PATH] = L"";
  GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
  const std::wstring prefix =
      std::wstring(appdata) + L"\\Microsoft\\Windows\\Start Menu\\Programs\\";

  winome::AppEntry vscode;
  vscode.id = "vscode.exe";
  vscode.name = "VSCode";
  vscode.name_lower = "vscode";
  vscode.launch_path = prefix + L"VSCode.lnk";
  vscode.from_user_programs = true;

  winome::AppEntry calc;
  calc.id = "microsoft.windowscalculator_8wekyb3d8bbwe!app";
  calc.name = "Calculator";
  calc.name_lower = "calculator";
  calc.aumid = L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
  calc.is_uwp = true;

  winome::AppEntry clip;
  clip.id = "clip.exe";
  clip.name = "Clip";
  clip.name_lower = "clip";
  clip.launch_path = prefix + L"Sub\\Clip.lnk";
  clip.folder_name = "Sub";
  clip.folder_order = 0;
  clip.from_user_programs = true;

  winome::AppEntry msys_bash;
  msys_bash.id = "msys2-bash";
  msys_bash.name = "MSYS2 Bash";
  msys_bash.name_lower = "msys2 bash";
  msys_bash.folder_name = "MSYS2";
  msys_bash.folder_order = 1;
  msys_bash.item_order = 10;
  msys_bash.from_user_programs = true;

  winome::AppEntry msys_mingw;
  msys_mingw.id = "msys2-ucrt64";
  msys_mingw.name = "MSYS2 UCRT64";
  msys_mingw.name_lower = "msys2 ucrt64";
  msys_mingw.folder_name = "MSYS2";
  msys_mingw.folder_order = 1;
  msys_mingw.item_order = 5;
  msys_mingw.from_user_programs = true;

  winome::AppEntry common_tool;
  common_tool.id = "common-tool";
  common_tool.name = "Common Tool";
  common_tool.name_lower = "common tool";
  common_tool.folder_name = "CommonSuite";
  common_tool.folder_order = 0;
  common_tool.item_order = 2;
  common_tool.from_user_programs = false;

  winome::AppEntry root_extra;
  root_extra.id = "root-extra";
  root_extra.name = "Root Extra";
  root_extra.name_lower = "root extra";
  root_extra.from_user_programs = true;
  root_extra.item_order = 12;

  const std::vector<winome::AppEntry> all{
      vscode, calc, clip, msys_bash, msys_mingw, common_tool, root_extra};
  const auto grid_items = winome::build_app_grid_items(all, pins, "");

  // Expected order:
  // 0: VSCode (pinned app)
  // 1: 工具 (pinned folder: Calculator + Clip)
  // 2: MSYS2 (unpinned user folder, children sorted by item_order: UCRT64 then Bash)
  // 3: CommonSuite (unpinned common folder)
  // 4: Root Extra (unpinned root app)
  CHECK(grid_items.size() == 5);
  CHECK(grid_items[0].kind == winome::AppGridItemKind::App);
  CHECK(grid_items[0].id == "vscode.exe");
  CHECK(grid_items[1].kind == winome::AppGridItemKind::Folder);
  CHECK(grid_items[1].children.size() == 2);
  CHECK(grid_items[2].kind == winome::AppGridItemKind::Folder);
  CHECK(grid_items[2].title == "MSYS2");
  CHECK(grid_items[2].children.size() == 2);
  CHECK(grid_items[2].children[0].id == "msys2-ucrt64");
  CHECK(grid_items[2].children[1].id == "msys2-bash");
  CHECK(grid_items[3].kind == winome::AppGridItemKind::Folder);
  CHECK(grid_items[3].title == "CommonSuite");
  CHECK(grid_items[4].kind == winome::AppGridItemKind::App);
  CHECK(grid_items[4].id == "root-extra");

  // Search query must flatten apps across folders.
  const auto search_items = winome::build_app_grid_items(all, pins, "ucrt64");
  CHECK(search_items.size() == 1);
  CHECK(search_items[0].kind == winome::AppGridItemKind::App);
  CHECK(search_items[0].id == "msys2-ucrt64");
}

void test_systray_v4_and_uia_candidates() {
  const auto v4_right = winome::build_tray_click_messages(
      WM_APP + 5, 77, 4, true, 123, 456);
  CHECK(v4_right.size() == 3);
  CHECK(v4_right[0].msg == WM_APP + 5);
  CHECK(v4_right[0].wparam == static_cast<uintptr_t>(MAKEWPARAM(123, 456)));
  CHECK(LOWORD(v4_right[0].lparam) == WM_RBUTTONDOWN);
  CHECK(HIWORD(v4_right[0].lparam) == 77);
  CHECK(LOWORD(v4_right[2].lparam) == WM_CONTEXTMENU);
  CHECK(HIWORD(v4_right[2].lparam) == 77);

  const auto v4_left = winome::build_tray_click_messages(
      WM_APP + 5, 42, 4, false, 10, 20);
  CHECK(v4_left.size() == 3);
  CHECK(LOWORD(v4_left[2].lparam) == (WM_USER + 0));
  CHECK(HIWORD(v4_left[2].lparam) == 42);

  const auto v3_right = winome::build_tray_click_messages(
      WM_APP + 1, 9, 3, true, 0, 0);
  CHECK(v3_right.size() == 3);
  CHECK(v3_right[0].wparam == 9);
  CHECK(v3_right[0].lparam == static_cast<intptr_t>(WM_RBUTTONDOWN));

  CHECK(winome::is_uia_tray_candidate("Steam", "", true));
  CHECK(!winome::is_uia_tray_candidate("Steam", "", false));
  CHECK(winome::is_uia_tray_candidate("FlClash", "NotifyItemIcon", false));
  CHECK(winome::is_uia_tray_candidate(" \xE6\x89\x93\xE5\xBC\x80 Chrome \xE4\xB8\xAD\xE7\x9A\x84 Gemini",
                                      "NotifyItemIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE7\xBD\x91\xE7\xBB\x9C MISAKA_00002\nInternet \xE8\xAE\xBF\xE9\x97\xAE",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE9\x9F\xB3\xE9\x87\x8F \xE5\x96\x87\xE5\x8F\xAD: 44%",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE7\x94\xB5\xE6\xBA\x90 \xE7\x94\xB5\xE6\xB1\xA0\xE7\x8A\xB6\xE6\x80\x81: 0%",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE9\x80\x9A\xE7\x9F\xA5 \xE6\xB2\xA1\xE6\x9C\x89\xE6\x96\xB0\xE9\x80\x9A\xE7\x9F\xA5",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE8\xA7\xA6\xE6\x91\xB8\xE9\x94\xAE\xE7\x9B\x98",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE6\x89\x98\xE7\x9B\x98\xE8\xBE\x93\xE5\x85\xA5\xE6\x8C\x87\xE7\xA4\xBA\xE5\x99\xA8 \xE4\xB8\xAD\xE6\x96\x87\xE6\xA8\xA1\xE5\xBC\x8F",
                                       "SystemTrayIcon", false));
  CHECK(winome::is_uia_tray_candidate("Clash Verge", "NotifyItemIcon_1", false));
  CHECK(!winome::is_uia_tray_candidate("Show Hidden Icons", "OverflowButton", true));

  const std::string tray_json = winome::systray_debug_inspect_json();
  CHECK(tray_json.find("\"items_count\"") != std::string::npos);
  CHECK(tray_json.find("\"stats\"") != std::string::npos);
  CHECK(tray_json.find("\"inspect_ms\"") != std::string::npos);
}

void test_overview_window_blacklist() {
  // "Windows 输入体验" / "Windows Input Experience" (TextInputHost).
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "Windows.UI.Core.CoreWindow",
      "C:\\Windows\\SystemApps\\MicrosoftWindows.Client.CBS_cw5n1h2txyewy\\TextInputHost.exe",
      "Windows \xE8\xBE\x93\xE5\x85\xA5\xE4\xBD\x93\xE9\xAA\x8C",
      true));
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "Windows.UI.Core.CoreWindow",
      "",
      "Windows\xE8\xBE\x93\xE5\x85\xA5\xE4\xBD\x93\xE9\xAA\x8C",
      false));
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "Windows.UI.Core.CoreWindow",
      "TextInputHost.exe",
      "Windows Input Experience",
      true));

  // Explorer's nameless, blank/ghost windows.
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\explorer.exe",
      "",
      true));
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "WorkerW",
      "explorer.exe",
      "   ",
      false));

  // Suspended / pre-launched / cloaked UWP "设置" / "Settings" ghost windows.
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\System32\\ApplicationFrameHost.exe",
      "\xE8\xAE\xBE\xE7\xBD\xAE",
      true, 0x2u, true));
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\System32\\ApplicationFrameHost.exe",
      "\xE8\xAE\xBE\xE7\xBD\xAE",
      true, 0x1u, false));
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "ApplicationFrameHost.exe",
      "Settings",
      true, 0x2u, true));
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "ApplicationFrameHost.exe",
      "\xE8\xA8\xAD\xE5\xAE\x9A",
      true, 0x2u, true));
  // Uncloaked but coreless splash-only UWP frame is also blacklisted.
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\System32\\ApplicationFrameHost.exe",
      "\xE8\xAE\xBE\xE7\xBD\xAE",
      false, 0u, false));
  // Any app-cloaked (DWM_CLOAKED_APP = 0x1) UWP app is blacklisted.
  CHECK(winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\System32\\ApplicationFrameHost.exe",
      "Microsoft Store",
      true, 0x1u, true));

  // Legitimate Explorer folders, live open UWP Settings, other-desktop UWP apps,
  // and regular user windows remain untouched.
  CHECK(!winome::is_overview_default_blacklisted_window_info(
      "CabinetWClass",
      "C:\\Windows\\explorer.exe",
      "WINOME-portable - \xE6\x96\x87\xE4\xBB\xB6\xE8\xB5\x84\xE6\xBA\x90\xE7\xAE\xA1\xE7\x90\x86\xE5\x99\xA8",
      false));
  CHECK(!winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\System32\\ApplicationFrameHost.exe",
      "\xE8\xAE\xBE\xE7\xBD\xAE",
      false, 0u, true));
  CHECK(!winome::is_overview_default_blacklisted_window_info(
      "ApplicationFrameWindow",
      "C:\\Windows\\System32\\ApplicationFrameHost.exe",
      "Calculator",
      true, 0x2u, true));
  CHECK(!winome::is_overview_default_blacklisted_window_info(
      "Chrome_WidgetWin_1",
      "chrome.exe",
      "Google Chrome",
      false));
  CHECK(!winome::is_overview_default_blacklisted_hwnd(nullptr, true));
  // Disabled setting must bypass filtering.
  CHECK(!winome::is_overview_default_blacklisted_hwnd(nullptr, false));
}

void test_winrt_safe_com_getter_and_notifications() {
  struct MockVtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
    ULONG (STDMETHODCALLTYPE* AddRef)(void*);
    ULONG (STDMETHODCALLTYPE* Release)(void*);
  };
  struct MockChild {
    const MockVtbl* vtbl = nullptr;
    ULONG refs = 1;
    int* destroy_count = nullptr;
  };
  static const MockVtbl kChildVtbl = {
      +[](void* self, REFIID, void** out) -> HRESULT {
        auto* c = static_cast<MockChild*>(self);
        ++c->refs;
        *out = self;
        return S_OK;
      },
      +[](void* self) -> ULONG {
        return ++static_cast<MockChild*>(self)->refs;
      },
      +[](void* self) -> ULONG {
        auto* c = static_cast<MockChild*>(self);
        const ULONG r = --c->refs;
        if (r == 0) {
          if (c->destroy_count != nullptr)
            ++(*c->destroy_count);
          delete c;
        }
        return r;
      },
  };

  struct MockOwnerVtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
    ULONG (STDMETHODCALLTYPE* AddRef)(void*);
    ULONG (STDMETHODCALLTYPE* Release)(void*);
    HRESULT (STDMETHODCALLTYPE* GetChild)(void*, void**);
  };
  enum class GetterMode { BorrowedNoAddRef, AddRefedShared, FreshPerCall };
  struct MockOwner {
    const MockOwnerVtbl* vtbl = nullptr;
    GetterMode mode = GetterMode::BorrowedNoAddRef;
    MockChild* child = nullptr;
    int* child_destroys = nullptr;
  };
  static const MockOwnerVtbl kOwnerVtbl = {
      +[](void*, REFIID, void** out) -> HRESULT {
        if (out != nullptr) *out = nullptr;
        return E_NOINTERFACE;
      },
      +[](void*) -> ULONG { return 1; },
      +[](void*) -> ULONG { return 1; },
      +[](void* self, void** out) -> HRESULT {
        auto* o = static_cast<MockOwner*>(self);
        if (o->mode == GetterMode::FreshPerCall) {
          *out = new MockChild{&kChildVtbl, 1, o->child_destroys};
          return S_OK;
        }
        if (o->mode == GetterMode::AddRefedShared)
          ++o->child->refs;
        *out = o->child;
        return S_OK;
      },
  };

  // Case 1: Buggy getter omitting AddRef() must compensate and prevent premature free.
  int destroys1 = 0;
  auto* child1 = new MockChild{&kChildVtbl, 1, &destroys1};
  MockOwner owner1{&kOwnerVtbl, GetterMode::BorrowedNoAddRef, child1, &destroys1};
  void* got1 = nullptr;
  bool comp1 = false;
  CHECK(SUCCEEDED(winome::winrt_acquire_com_getter_safe(&owner1, 3, &got1, &comp1)));
  CHECK(got1 == child1);
  CHECK(comp1);
  CHECK(child1->refs == 2);
  CHECK(kChildVtbl.Release(got1) == 1);
  CHECK(destroys1 == 0);
  CHECK(kChildVtbl.Release(child1) == 0);
  CHECK(destroys1 == 1);

  // Case 2: Standard getter calling AddRef() must NOT double-AddRef / leak.
  int destroys2 = 0;
  auto* child2 = new MockChild{&kChildVtbl, 1, &destroys2};
  MockOwner owner2{&kOwnerVtbl, GetterMode::AddRefedShared, child2, &destroys2};
  void* got2 = nullptr;
  bool comp2 = true;
  CHECK(SUCCEEDED(winome::winrt_acquire_com_getter_safe(&owner2, 3, &got2, &comp2)));
  CHECK(got2 == child2);
  CHECK(!comp2);
  CHECK(child2->refs == 2);
  CHECK(kChildVtbl.Release(got2) == 1);
  CHECK(destroys2 == 0);
  CHECK(kChildVtbl.Release(child2) == 0);
  CHECK(destroys2 == 1);

  // Case 3: Getter creating fresh object per call cleans up probe copy without leak.
  int destroys3 = 0;
  MockOwner owner3{&kOwnerVtbl, GetterMode::FreshPerCall, nullptr, &destroys3};
  void* got3 = nullptr;
  bool comp3 = true;
  CHECK(SUCCEEDED(winome::winrt_acquire_com_getter_safe(&owner3, 3, &got3, &comp3)));
  CHECK(got3 != nullptr);
  CHECK(!comp3);
  CHECK(destroys3 == 1);  // second probe instance released immediately
  CHECK(static_cast<MockChild*>(got3)->refs == 1);
  CHECK(kChildVtbl.Release(got3) == 0);
  CHECK(destroys3 == 2);

  // Live WinRT notification poll regression check under concurrent 104-byte heap noise.
  for (int i = 0; i < 8; ++i) {
    std::vector<winome::WinomeSystemNotification> notifs;
    bool allowed = false;
    (void)winome::winrt_get_notifications(&notifs, &allowed);
    for (int k = 0; k < 16; ++k) {
      void* p = HeapAlloc(GetProcessHeap(), 0, 104);
      if (p != nullptr)
        HeapFree(GetProcessHeap(), 0, p);
    }
  }
  winome::winrt_shutdown();
}

void test_win_hotkey_passthrough_classification() {
  using winome::WinKeyComboAction;

  // Plain Win+Tab remaps to Start Menu; modified Tab combos pass through.
  CHECK(winome::classify_win_key_combo(VK_TAB, false, false, false, false, false) ==
        WinKeyComboAction::StartMenu);
  CHECK(winome::classify_win_key_combo(VK_TAB, false, false, true, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_TAB, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_TAB, true, false, false, true, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_TAB, false, false, false, false, true) ==
        WinKeyComboAction::PassthroughCombo);

  // Non-conflicting Windows shortcuts (e.g. Win+Arrows Snap, Win+V clipboard, Win+E, Win+R, Win+Shift+S).
  CHECK(winome::classify_win_key_combo(VK_LEFT, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_RIGHT, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_UP, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_DOWN, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('V', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('E', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('R', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('S', false, false, true, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('L', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);

  // Modifiers pass through without prematurely re-injecting Win so chords like
  // Win+Shift+PageUp never leak Win and Win+Shift+S / Win+Ctrl+Left compose cleanly.
  CHECK(winome::classify_win_key_combo(VK_LSHIFT, false, false, false, false, false) ==
        WinKeyComboAction::ModifierPassthrough);
  CHECK(winome::classify_win_key_combo(VK_LCONTROL, false, false, false, false, false) ==
        WinKeyComboAction::ModifierPassthrough);
  CHECK(winome::classify_win_key_combo(VK_LMENU, true, false, false, true, false) ==
        WinKeyComboAction::ModifierPassthrough);
  CHECK(winome::is_win_combo_modifier_vk(VK_RSHIFT));
  CHECK(winome::is_win_combo_modifier_vk(VK_RCONTROL));
  CHECK(winome::is_win_combo_modifier_vk(VK_RMENU));
  CHECK(!winome::is_win_combo_modifier_vk('V'));

  // WINOME workspace switching shortcuts: Win(+Shift)+PageUp/PageDown.
  CHECK(winome::classify_win_key_combo(VK_PRIOR, false, false, false, false, false) ==
        WinKeyComboAction::WorkspacePrev);
  CHECK(winome::classify_win_key_combo(VK_NEXT, false, false, true, false, false) ==
        WinKeyComboAction::WorkspaceNext);
  // Win+Ctrl+PageUp / Win+Alt+PageUp do not conflict with WINOME workspaces.
  CHECK(winome::classify_win_key_combo(VK_PRIOR, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_NEXT, true, false, false, true, false) ==
        WinKeyComboAction::PassthroughCombo);

  // Native Virtual Desktop hotkeys pass through with VD sync hint.
  CHECK(winome::classify_win_key_combo(VK_LEFT, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);
  CHECK(winome::classify_win_key_combo(VK_RIGHT, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);
  CHECK(winome::classify_win_key_combo('D', false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);
  CHECK(winome::classify_win_key_combo(VK_F4, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);

  // In-process resolution for Win+Ctrl+{Left,Right,D,F4}.
  using winome::VdComboInProcessAction;
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_LEFT, false, false, false, false, true, true) ==
        VdComboInProcessAction::SwitchPrev);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_RIGHT, false, false, false, true, false, false) ==
        VdComboInProcessAction::SwitchNext);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_LEFT, false, false, false, false, false, true) ==
        VdComboInProcessAction::Passthrough);

  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, false, false, false, true, true) ==
        VdComboInProcessAction::CreateAndSwitch);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_F4, false, false, false, false, true, true) ==
        VdComboInProcessAction::RemoveCurrent);
  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, false, false, false, true, false) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_F4, false, false, false, false, true, false) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, false, false, true, false, false) ==
        VdComboInProcessAction::CreateAndSwitch);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_F4, false, false, false, true, false, false) ==
        VdComboInProcessAction::RemoveCurrent);

  // Extra modifiers or already-injected Win fall back to Passthrough.
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_LEFT, true, false, false, true, true, true) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, true, false, true, true, true) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_RIGHT, false, false, true, true, true, true) ==
        VdComboInProcessAction::Passthrough);

  // Zero-injection Win key release masking decision and atomic INPUT sequence.
  CHECK(winome::should_mask_win_key_release(true, false));
  CHECK(winome::should_mask_win_key_release(false, true));
  CHECK(winome::should_mask_win_key_release(true, true));
  CHECK(!winome::should_mask_win_key_release(false, false));

  const ULONG_PTR kExtra = 0x574E4F31u;
  const auto mask_inputs = winome::make_start_menu_mask_release_inputs(VK_LWIN, kExtra);
  CHECK(mask_inputs.size() == 3);
  CHECK(mask_inputs[0].type == INPUT_KEYBOARD);
  CHECK(mask_inputs[0].ki.wVk == winome::kStartMenuMaskVk);
  CHECK((mask_inputs[0].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
  CHECK(mask_inputs[0].ki.dwExtraInfo == kExtra);
  CHECK(mask_inputs[1].type == INPUT_KEYBOARD);
  CHECK(mask_inputs[1].ki.wVk == winome::kStartMenuMaskVk);
  CHECK((mask_inputs[1].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
  CHECK(mask_inputs[1].ki.dwExtraInfo == kExtra);
  CHECK(mask_inputs[2].type == INPUT_KEYBOARD);
  CHECK(mask_inputs[2].ki.wVk == VK_LWIN);
  CHECK((mask_inputs[2].ki.dwFlags & (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY)) ==
        (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY));
  CHECK(mask_inputs[2].ki.dwExtraInfo == kExtra);

  // XamlExplorerHostIslandWindow preservation: keep fullscreen Alt+Tab / Task View
  // and half-screen Windows 11 Snap Assist, while suppressing small OSDs and narrow flyouts.
  const RECT mon{0, 0, 1920, 1080};
  CHECK(winome::should_preserve_xaml_island_rect(RECT{0, 0, 1920, 1080}, mon));
  CHECK(winome::should_preserve_xaml_island_rect(RECT{960, 32, 1920, 1080}, mon));
  CHECK(winome::should_preserve_xaml_island_rect(RECT{0, 540, 1920, 1080}, mon));
  CHECK(!winome::should_preserve_xaml_island_rect(RECT{860, 960, 1060, 1020}, mon));
  CHECK(!winome::should_preserve_xaml_island_rect(RECT{1520, 340, 1900, 1040}, mon));
  CHECK(!winome::should_preserve_xaml_island_rect(RECT{0, 0, 0, 0}, mon));
}

void test_workarea_clamp_guard_and_fullscreen_hysteresis() {
  const RECT mon{0, 0, 1920, 1080};

  // Panel height sanitization rejects 0, negative, and bloated values.
  CHECK(winome::clamp_panel_height_for_monitor(mon, 32, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, 0, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, -50, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, 600, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, 1080, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(RECT{0, 0, 0, 0}, 32, 32) == 0);

  const RECT panel_rc = winome::compute_primary_panel_rect(mon, 32);
  CHECK(panel_rc.left == 0);
  CHECK(panel_rc.top == 0);
  CHECK(panel_rc.right == 1920);
  CHECK(panel_rc.bottom == 32);

  // Post-exit workarea repair: clears lingering top 32px strip while preserving
  // Explorer's restored bottom/side taskbar band (and leaves top-docked native
  // taskbars untouched).
  {
    RECT fixed{};
    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 32, 1920, 1032}, false, &fixed));
    CHECK(fixed.left == 0 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1032);

    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 32, 1920, 1080}, false, &fixed));
    CHECK(fixed.left == 0 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1080);

    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{64, 32, 1920, 1080}, false, &fixed));
    CHECK(fixed.left == 64 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1080);

    CHECK(!winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 0, 1920, 1032}, false, &fixed));
    CHECK(!winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 48, 1920, 1080}, true, &fixed));

    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 0, 0, 0}, false, &fixed));
    CHECK(fixed.left == 0 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1080);
  }

  // WorkareaAssertGuard: skips unchanged, skips hidden, skips mid-drag, and backs off loops.
  winome::WorkareaAssertGuard guard;
  const RECT want{0, 32, 1920, 1080};
  const RECT reset{0, 0, 1920, 1080};

  CHECK(guard.evaluate(1000, want, want, true, false, false) ==
        winome::WorkareaAssertAction::SkipUnchanged);
  CHECK(guard.evaluate(1100, want, reset, true, true, false) ==
        winome::WorkareaAssertAction::SkipHidden);
  CHECK(guard.pending_after_defer);
  CHECK(guard.evaluate(1200, want, reset, true, false, true) ==
        winome::WorkareaAssertAction::SkipInMoveSize);
  CHECK(guard.evaluate(1300, want, reset, false, false, false) ==
        winome::WorkareaAssertAction::SkipInvalidMonitor);

  // Burst protection: applies at >=120ms intervals up to 8 times in 3s, then backs off 1s.
  CHECK(guard.evaluate(2000, want, reset, true, false, false) ==
        winome::WorkareaAssertAction::Apply);
  CHECK(guard.evaluate(2050, want, reset, true, false, false) ==
        winome::WorkareaAssertAction::DeferCooldown);
  for (int k = 1; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
    CHECK(guard.evaluate(2000 + k * 150, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
  }
  CHECK(guard.evaluate(2000 + winome::WorkareaAssertGuard::kMaxBurstApplies * 150,
                       want, reset, true, false, false) ==
        winome::WorkareaAssertAction::DeferBackoff);
  // Once 1s backoff expires and workarea stays matching across the window, burst counter clears.
  CHECK(guard.evaluate(6500, want, want, true, false, false) ==
        winome::WorkareaAssertAction::SkipUnchanged);
  CHECK(guard.evaluate(6700, want, reset, true, false, false) ==
        winome::WorkareaAssertAction::Apply);
  // Lifting workarea top enters 600ms settle grace so async window resize never
  // triggers false zoomed fullscreen hides.
  CHECK(guard.in_settle_grace(6700));
  CHECK(guard.in_settle_grace(7299));
  CHECK(!guard.in_settle_grace(7300));

  // Fullscreen bounds check: rejects near-edge undersized windows & unreserved zoomed windows.
  const RECT reserved_wa{0, 32, 1920, 1080};
  const RECT unreserved_wa{0, 0, 1920, 1080};
  // Normal window near screen edge (6px inset, e.g. from DWM shadow without extended frame).
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{5, 0, 1915, 1075}, mon, reserved_wa, false));
  // Genuine fullscreen covering full monitor.
  CHECK(winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, false));
  // Normal maximized window stops at reserved workarea top (32) -> NOT fullscreen.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 32, 1920, 1080}, mon, reserved_wa, true));
  // Zoomed window when workarea top was reset to 0 -> still NOT fullscreen.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, unreserved_wa, true));
  // Decorated maximized window (WS_CAPTION + IsZoomed) even if touching top=0 -> NOT fullscreen.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, true, 2, true, false));
  // Undecorated zoomed window during post-workarea settle grace -> NOT fullscreen yet.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, true, 2, false, true));
  // Zoomed borderless fullscreen explicitly extending above reserved top (32 -> 0) -> fullscreen.
  CHECK(winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, true));

  // FullscreenHysteresisTracker: holds during transient overlays & 160ms unhide debounce.
  winome::FullscreenHysteresisTracker tracker;
  HMONITOR fake_mon = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1234));

  winome::FullscreenEvalInput in{};
  in.now_ms = 1000;
  in.raw_fullscreen_mon = fake_mon;
  auto res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);

  // Transient null/IME/owned popup while fullscreen window still covers monitor -> stays hidden!
  in = {};
  in.now_ms = 1200;
  in.currently_hidden = true;
  in.fg_is_transient_or_null = true;
  in.tracked_fs_still_covering = true;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);
  CHECK(!res.schedule_unhide_timer);

  // Brief non-fullscreen transition -> holds during 160ms debounce, then unhides cleanly.
  in = {};
  in.now_ms = 2000;
  in.currently_hidden = true;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);
  CHECK(res.schedule_unhide_timer);
  CHECK(res.unhide_delay_ms == 160);

  in.now_ms = 2100;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);

  in.now_ms = 2160;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);

  // Opening Overview always unhides immediately (0ms).
  in = {};
  in.now_ms = 3000;
  in.currently_hidden = true;
  in.overview_open = true;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.cancel_unhide_timer);

  // Opening a top-bar Popover unhides immediately and never allows fullscreen re-hide.
  in = {};
  in.now_ms = 3500;
  in.currently_hidden = true;
  in.popover_open = true;
  in.raw_fullscreen_mon = fake_mon;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.cancel_unhide_timer);
  CHECK(res.cancel_hide_timer);

  // Runtime enter-fullscreen debounce (80ms) suppresses transient 1-frame flash hides.
  winome::FullscreenHysteresisTracker debounced_tracker(80);
  in = {};
  in.now_ms = 4000;
  in.raw_fullscreen_mon = fake_mon;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.schedule_hide_timer);
  CHECK(res.hide_delay_ms == 80);

  // If transient fullscreen vanishes at 40ms, panel never blinked hidden.
  in = {};
  in.now_ms = 4040;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.cancel_hide_timer);

  // Sustained fullscreen for >=80ms hides cleanly.
  in = {};
  in.now_ms = 5000;
  in.raw_fullscreen_mon = fake_mon;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  in.now_ms = 5080;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);

  // Escalating workarea backoff: repeated overwrites probe once after each
  // backoff and double backoff duration up to 8s, resetting on SkipUnchanged.
  {
    winome::WorkareaAssertGuard esc;
    int64_t t = 1000;
    for (int k = 0; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
      CHECK(esc.evaluate(t, want, reset, true, false, false) ==
            winome::WorkareaAssertAction::Apply);
      t += 150;
    }
    // Exceeding kMaxBurstApplies triggers kBackoffDurationMs backoff (consecutive_backoff_count = 1).
    const int64_t base_backoff = winome::WorkareaAssertGuard::kBackoffDurationMs;
    CHECK(esc.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(esc.backoff_until_ms == t + base_backoff);
    // Waking right after backoff allows 1 probe apply.
    t += base_backoff + 20;
    CHECK(esc.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
    // Immediate overwrite 220ms later escalates backoff to 2 * kBackoffDurationMs.
    t += 220;
    CHECK(esc.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(esc.backoff_until_ms == t + base_backoff * 2);
    CHECK(esc.remaining_defer_ms(t) >= base_backoff * 2);
    // Once workarea sticks past backoff + stable reset, escalation resets cleanly.
    t += base_backoff * 2 + winome::WorkareaAssertGuard::kStableResetMs;
    CHECK(esc.evaluate(t, want, want, true, false, false) ==
          winome::WorkareaAssertAction::SkipUnchanged);
    CHECK(esc.consecutive_backoff_count == 0);
  }

  // Standard vs borderless fullscreen frame style classification.
  {
    CHECK(winome::has_standard_maximized_frame_style(WS_OVERLAPPEDWINDOW));
    CHECK(winome::has_standard_maximized_frame_style(WS_CAPTION));
    // Custom-chrome maximized window without WS_CAPTION but with resize frame + max box.
    CHECK(winome::has_standard_maximized_frame_style(WS_THICKFRAME | WS_MAXIMIZEBOX));
    // Borderless fullscreen popup window has neither WS_CAPTION nor resizable frame.
    CHECK(!winome::has_standard_maximized_frame_style(WS_POPUP | WS_VISIBLE));
  }

  // Per-monitor hysteresis isolation: hiding monitor 2 does not bypass monitor 1's debounce.
  {
    winome::FullscreenHysteresisTracker mon1_tracker(80);
    winome::FullscreenHysteresisTracker mon2_tracker(80);
    HMONITOR fake_mon2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x5678));

    winome::FullscreenEvalInput in2{};
    in2.now_ms = 1000;
    in2.raw_fullscreen_mon = fake_mon2;
    CHECK(mon2_tracker.step(in2).effective_fullscreen_mon == nullptr);
    in2.now_ms = 1080;
    CHECK(mon2_tracker.step(in2).effective_fullscreen_mon == fake_mon2);

    // Monitor 1 starts visible even though Monitor 2 is hidden -> still waits 80ms.
    winome::FullscreenEvalInput in1{};
    in1.now_ms = 1100;
    in1.currently_hidden = false;
    in1.raw_fullscreen_mon = fake_mon;
    auto r1 = mon1_tracker.step(in1);
    CHECK(r1.effective_fullscreen_mon == nullptr);
    CHECK(r1.schedule_hide_timer);
    CHECK(r1.hide_delay_ms == 80);
  }

  // Stage 1: Per-monitor DPI physical height scaling (matches GTK4 Win32 scale).
  {
    CHECK(winome::compute_panel_scale_for_dpi(96) == 1);
    CHECK(winome::compute_panel_scale_for_dpi(120) == 1);
    CHECK(winome::compute_panel_scale_for_dpi(144) == 1);
    CHECK(winome::compute_panel_scale_for_dpi(192) == 2);
    CHECK(winome::compute_panel_scale_for_dpi(288) == 3);
    CHECK(winome::compute_panel_scale_for_dpi(0) == 1);
    CHECK(winome::compute_panel_physical_height_for_dpi(32, 96) == 32);
    CHECK(winome::compute_panel_physical_height_for_dpi(32, 192) == 64);
    CHECK(winome::compute_panel_physical_height_for_dpi(32, 288) == 96);
    CHECK(winome::clamp_panel_height_for_monitor(RECT{0, 0, 3840, 2160}, 96, 32) == 96);
  }

  // Stage 1: frame_overhang & incremental maximized refit (WinRust placement.rs).
  {
    const RECT old_w{0, 0, 1920, 1032};
    const RECT new_w{0, 32, 1920, 1080};
    LONG fx = 0, fy = 0;
    // Standard WS_THICKFRAME window overhanging old_w by 8px keeps (8, 8).
    winome::compute_maximized_frame_overhang(
        RECT{-8, -8, 1928, 1040}, old_w, 8, 8, true, &fx, &fy);
    CHECK(fx == 8 && fy == 8);
    // Frameless / custom-inset window sitting inside old_w gets (0, 0).
    winome::compute_maximized_frame_overhang(
        RECT{0, 0, 1920, 1032}, old_w, 8, 8, true, &fx, &fy);
    CHECK(fx == 0 && fy == 0);
    // Non-thickframe window gets (0, 0) even if touching outside.
    winome::compute_maximized_frame_overhang(
        RECT{-8, -8, 1928, 1040}, old_w, 8, 8, false, &fx, &fy);
    CHECK(fx == 0 && fy == 0);

    // Incremental refit: top bar takes 32px, hidden taskbar releases bottom 48px.
    const RECT refit = winome::compute_incremental_maximized_refit_rect(
        RECT{-8, -8, 1928, 1040}, old_w, new_w, 8, 8, false);
    CHECK(refit.left == -8 && refit.top == 24 && refit.right == 1928 &&
          refit.bottom == 1088);

    // refit_all=true right after WM_DISPLAYCHANGE aligns all 4 edges.
    const RECT refit_all = winome::compute_incremental_maximized_refit_rect(
        RECT{100, 100, 1800, 900}, new_w, new_w, 8, 8, true);
    CHECK(refit_all.left == -8 && refit_all.top == 24 &&
          refit_all.right == 1928 && refit_all.bottom == 1088);

    // Captionless F11 fullscreen window (WS_THICKFRAME | WS_MAXIMIZEBOX, no
    // WS_CAPTION) covering the monitor must ALWAYS be skipped by refit.
    CHECK(winome::is_zoomed_fullscreen_skip_refit(
        mon, mon, WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MAXIMIZE));
    // Standard WS_CAPTION maximized window touching monitor top is NOT skipped.
    CHECK(!winome::is_zoomed_fullscreen_skip_refit(
        mon, mon, WS_OVERLAPPEDWINDOW | WS_MAXIMIZE));
    // Non-covering captionless window is NOT skipped.
    CHECK(!winome::is_zoomed_fullscreen_skip_refit(
        RECT{0, 32, 1920, 1080}, mon, WS_THICKFRAME | WS_MAXIMIZEBOX));
  }

  // Stage 1: fit_normal (rcNormalPosition workspace clamp, WinRust #268).
  {
    const RECT work_top{0, 32, 1920, 1080};
    const RECT ws = winome::compute_workspace_rect_for_placement(work_top, mon);
    CHECK(ws.left == 0 && ws.top == 0 && ws.right == 1920 && ws.bottom == 1048);

    RECT clamped{};
    // Window whose saved normal position was full 1920x1080 (spills past bottom
    // of 1048 workspace height) gets shrunk into [0, 0, 1920, 1048].
    CHECK(winome::clamp_normal_placement_rect(
        RECT{0, 0, 1920, 1080}, work_top, mon, &clamped));
    CHECK(clamped.left == 0 && clamped.top == 0 && clamped.right == 1920 &&
          clamped.bottom == 1048);

    // Window positioned off the top/left edge (-12, -20) gets pushed inside.
    CHECK(winome::clamp_normal_placement_rect(
        RECT{-12, -20, 800, 600}, work_top, mon, &clamped));
    CHECK(clamped.left == 0 && clamped.top == 0 && clamped.right == 812 &&
          clamped.bottom == 620);

    // Already inside workspace -> unchanged (returns false).
    CHECK(!winome::clamp_normal_placement_rect(
        RECT{100, 100, 900, 700}, work_top, mon, &clamped));
  }

  // Stage 1: fit_restored (oversized restored window clamp, WinRust #268).
  {
    const RECT work_top{0, 32, 1920, 1080};
    RECT target{};
    // Framed window stuck at monitor + 16px border (1936 x 1096) -> clamp to work.
    CHECK(winome::compute_oversized_restored_clamp(
        RECT{-8, -8, 1928, 1088}, mon, work_top, true, &target));
    CHECK(target.left == 0 && target.top == 32 && target.right == 1920 &&
          target.bottom == 1080);
    // Unframed window -> untouched.
    CHECK(!winome::compute_oversized_restored_clamp(
        RECT{-8, -8, 1928, 1088}, mon, work_top, false, &target));
    // Normal restored window -> untouched.
    CHECK(!winome::compute_oversized_restored_clamp(
        RECT{100, 100, 1100, 800}, mon, work_top, true, &target));
    // Multi-monitor spanning window (much larger than mon+32) -> untouched.
    CHECK(!winome::compute_oversized_restored_clamp(
        RECT{0, 0, 3000, 1096}, mon, work_top, true, &target));
  }

  // Stage 1: Secondary monitor workarea reclaims hidden taskbar bottom strip
  // and multi-monitor drift detector catches secondary-only loss (#601).
  {
    const RECT sec_mon{1920, 0, 3840, 1080};
    const RECT sec_with_bottom_tb{1920, 0, 3840, 1032};
    const RECT sec_reclaimed = winome::compute_desired_secondary_workarea_rect(
        sec_mon, sec_with_bottom_tb, 32, false);
    CHECK(sec_reclaimed.left == 1920 && sec_reclaimed.top == 32 &&
          sec_reclaimed.right == 3840 && sec_reclaimed.bottom == 1080);
    const RECT sec_preserved = winome::compute_desired_secondary_workarea_rect(
        sec_mon, sec_with_bottom_tb, 32, true);
    CHECK(sec_preserved.left == 1920 && sec_preserved.top == 32 &&
          sec_preserved.right == 3840 && sec_preserved.bottom == 1032);

    winome::MonitorWorkareaCheck checks[2] = {
        {RECT{0, 32, 1920, 1080}, RECT{0, 32, 1920, 1080}, false},
        {RECT{1920, 32, 3840, 1080}, RECT{1920, 0, 3840, 1080}, false},
    };
    CHECK(winome::has_any_monitor_workarea_drifted(checks, 2));
    checks[1].current_work = RECT{1920, 32, 3840, 1080};
    CHECK(!winome::has_any_monitor_workarea_drifted(checks, 2));
  }

  // Stage 2: AppBar sane_edge & deduplication state (WinRust #106 & LAST_APPBAR).
  {
    CHECK(winome::sanitize_appbar_edge_offset(0, 1080) == 0);
    CHECK(winome::sanitize_appbar_edge_offset(40, 1080) == 40);
    CHECK(winome::sanitize_appbar_edge_offset(270, 1080) == 270);
    CHECK(winome::sanitize_appbar_edge_offset(271, 1080) == 0);  // > mon_h/4
    CHECK(winome::sanitize_appbar_edge_offset(-10, 1080) == 0);

    // Corrupt Explorer ABM_QUERYPOS reply pushing top bar to middle of screen.
    const RECT sane_band = winome::compute_appbar_top_band(
        mon, RECT{0, 540, 1920, 572}, 32);
    CHECK(sane_band.left == 0 && sane_band.top == 0 &&
          sane_band.right == 1920 && sane_band.bottom == 32);

    // Valid small offset (e.g. another 30px top AppBar) preserved cleanly.
    const RECT stacked_band = winome::compute_appbar_top_band(
        mon, RECT{0, 30, 1920, 62}, 32);
    CHECK(stacked_band.left == 0 && stacked_band.top == 30 &&
          stacked_band.right == 1920 && stacked_band.bottom == 62);

    winome::AppBarDedupState dedup;
    CHECK(dedup.should_send_setpos(ABE_TOP, sane_band));
    CHECK(!dedup.should_send_setpos(ABE_TOP, sane_band));  // deduplicated
    CHECK(dedup.should_send_setpos(ABE_TOP, stacked_band));
    dedup.registered = true;
    dedup.reset_for_explorer_restart();
    CHECK(!dedup.registered);
    CHECK(dedup.should_send_setpos(ABE_TOP, stacked_band));

    // Multi-monitor AppBar targets: negative-origin secondary monitor (e.g.
    // below primary at left=-9, top=1080) preserves exact virtual coordinates,
    // filters invalid rects, deduplicates identical monitor rects, and detects
    // strip/topology diffs cleanly.
    const RECT neg_sec{-9, 1080, 2039, 2616};
    const RECT neg_sec_band = winome::compute_appbar_top_band(
        neg_sec, RECT{-9, 1080, 2039, 1112}, 32);
    CHECK(neg_sec_band.left == -9 && neg_sec_band.top == 1080 &&
          neg_sec_band.right == 2039 && neg_sec_band.bottom == 1112);
    // Corrupt ABM_QUERYPOS reply snapping negative-origin secondary bar to
    // primary origin (top=0 -> offset=-1080) sanitizes back to neg_sec.top.
    const RECT neg_sec_clamped = winome::compute_appbar_top_band(
        neg_sec, RECT{0, 0, 1920, 32}, 32);
    CHECK(neg_sec_clamped.left == -9 && neg_sec_clamped.top == 1080 &&
          neg_sec_clamped.right == 2039 && neg_sec_clamped.bottom == 1112);

    const std::vector<winome::AppBarBandTarget> raw_targets = {
        {mon, 32},
        {RECT{0, 0, 0, 0}, 32},
        {neg_sec, 0},
        {neg_sec, 32},
        {mon, 40},  // duplicate monitor rect -> filtered
    };
    const auto norm = winome::normalize_appbar_band_targets(raw_targets);
    CHECK(norm.size() == 2);
    CHECK(norm[0].monitor_rect.left == 0 && norm[0].strip_height == 32);
    CHECK(norm[1].monitor_rect.left == -9 && norm[1].monitor_rect.top == 1080 &&
          norm[1].strip_height == 32);
    CHECK(winome::same_appbar_band_targets(
        norm, {{mon, 32}, {neg_sec, 32}}));
    CHECK(!winome::same_appbar_band_targets(
        norm, {{mon, 32}, {neg_sec, 48}}));
    CHECK(!winome::same_appbar_band_targets(norm, {{mon, 32}}));
  }

  // Self-hosted Shell_TrayWnd protocol helpers (WinRust tray.rs / tray_icon.rs).
  {
    // Blinking icon frame rules (#622).
    CHECK(winome::classify_tray_icon_frame(true, true, false) ==
          winome::TrayIconFrameAction::Clear);
    CHECK(winome::classify_tray_icon_frame(false, true, false) ==
          winome::TrayIconFrameAction::Keep);
    CHECK(winome::classify_tray_icon_frame(true, false, true) ==
          winome::TrayIconFrameAction::Show);
    CHECK(winome::classify_tray_icon_frame(true, false, false) ==
          winome::TrayIconFrameAction::Keep);

    // Built-in Explorer volume/network/power GUID filter.
    std::array<uint8_t, 16> vol_guid = {0x73, 0xAE, 0x20, 0x78, 0xE3, 0x23,
                                        0x29, 0x42, 0x82, 0xC1, 0xE4, 0x1C,
                                        0xB6, 0x7D, 0x5B, 0x9C};
    std::array<uint8_t, 16> net_guid = vol_guid;
    net_guid[0] = 0x74;
    std::array<uint8_t, 16> pwr_guid = vol_guid;
    pwr_guid[0] = 0x75;
    std::array<uint8_t, 16> other_guid = vol_guid;
    other_guid[0] = 0x76;
    CHECK(winome::is_explorer_builtin_tray_guid(vol_guid));
    CHECK(winome::is_explorer_builtin_tray_guid(net_guid));
    CHECK(winome::is_explorer_builtin_tray_guid(pwr_guid));
    CHECK(!winome::is_explorer_builtin_tray_guid(other_guid));

    // WM_COPYDATA (dwData=1) strict length check & parsing.
    std::vector<uint8_t> short_buf(100, 0);
    winome::ParsedTrayCopyData parsed{};
    CHECK(!winome::parse_tray_copydata(short_buf.data(), short_buf.size(), &parsed));

    std::vector<uint8_t> buf(964, 0);
    auto write_u32 = [&](size_t off, uint32_t v) {
      buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
      buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
      buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
      buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    write_u32(4, winome::kTrayNimAdd);
    write_u32(12, 0x00123456u);
    write_u32(16, 42u);
    write_u32(20, winome::kTrayNifMessage | winome::kTrayNifIcon |
                      winome::kTrayNifTip | winome::kTrayNifState |
                      winome::kTrayNifGuid);
    write_u32(24, WM_APP + 7);
    write_u32(28, 0x00ABCDEFu);
    const wchar_t* sample_tip = L"WeChat";
    for (size_t i = 0; sample_tip[i] != L'\0'; ++i) {
      buf[32 + i * 2] = static_cast<uint8_t>(sample_tip[i] & 0xFF);
      buf[32 + i * 2 + 1] = static_cast<uint8_t>((sample_tip[i] >> 8) & 0xFF);
    }
    write_u32(288, 1u);
    write_u32(292, 1u);
    write_u32(808, 4u);
    std::memcpy(buf.data() + 944, other_guid.data(), 16);

    CHECK(winome::parse_tray_copydata(buf.data(), buf.size(), &parsed));
    CHECK(parsed.op == winome::kTrayNimAdd);
    CHECK(parsed.hwnd == 0x00123456u);
    CHECK(parsed.uid == 42u);
    CHECK(parsed.callback_msg == WM_APP + 7);
    CHECK(parsed.raw_hicon == 0x00ABCDEFu);
    CHECK(parsed.tip_wide == L"WeChat");
    CHECK(parsed.state == 1u && parsed.state_mask == 1u);
    CHECK(parsed.version == 4u);
    CHECK(parsed.has_guid && parsed.guid == other_guid);

    // WM_COPYDATA (dwData=3) Shell_NotifyIconGetRect parsing & packing.
    std::vector<uint8_t> qbuf(40, 0);
    qbuf[4] = 1;  // op=1 (left/top)
    qbuf[16] = 0x56; qbuf[17] = 0x34; qbuf[18] = 0x12;
    qbuf[20] = 42;
    winome::ParsedIconRectQuery rq{};
    CHECK(winome::parse_icon_rect_query(qbuf.data(), qbuf.size(), &rq));
    CHECK(rq.op == 1 && rq.hwnd == 0x00123456u && rq.uid == 42u && !rq.has_guid);
    LRESULT packed_pos = 0;
    LRESULT packed_sz = 0;
    CHECK(winome::pack_icon_rect_lresult(1, RECT{1600, 4, 1624, 28}, &packed_pos));
    CHECK(winome::pack_icon_rect_lresult(2, RECT{1600, 4, 1624, 28}, &packed_sz));
    CHECK((static_cast<uint32_t>(packed_pos) & 0xFFFFu) == 1600u);
    CHECK(((static_cast<uint32_t>(packed_pos) >> 16) & 0xFFFFu) == 4u);
    CHECK((static_cast<uint32_t>(packed_sz) & 0xFFFFu) == 24u);
    CHECK(((static_cast<uint32_t>(packed_sz) >> 16) & 0xFFFFu) == 24u);

    // WM_COPYDATA (dwData=0) AppBar request parsing (x64 & WoW64).
    std::vector<uint8_t> ab64(0x40, 0);
    ab64[0x28] = ABM_GETTASKBARPOS;
    ab64[0x30] = 0x78; ab64[0x31] = 0x56;
    ab64[0x38] = 0x34; ab64[0x39] = 0x12;
    winome::ParsedAppBarRequest abr{};
    CHECK(winome::parse_appbar_copydata(ab64.data(), ab64.size(), &abr));
    CHECK(abr.dw_message == ABM_GETTASKBARPOS && abr.shared_handle == 0x5678u &&
          abr.pid == 0x1234u);

    // Click message builder (v4 right click + v3 double left click).
    const auto rmsgs = winome::build_tray_host_click_messages(
        WM_APP + 1, 9, 4, true, false, 1500, 20);
    CHECK(rmsgs.size() == 3);
    CHECK((rmsgs[0].wparam & 0xFFFFu) == 1500u);
    CHECK(((rmsgs[0].wparam >> 16) & 0xFFFFu) == 20u);
    CHECK((rmsgs[2].lparam & 0xFFFFu) == WM_CONTEXTMENU);
    CHECK(((rmsgs[2].lparam >> 16) & 0xFFFFu) == 9u);

    const auto dmsgs = winome::build_tray_host_click_messages(
        WM_APP + 1, 9, 3, false, true, 1500, 20);
    CHECK(dmsgs.size() == 4);
    CHECK(dmsgs[2].lparam == 0x0400);  // NIN_SELECT
    CHECK(dmsgs[3].lparam == WM_LBUTTONDBLCLK);

    // ITaskbarList TaskbandHWND skip-set (DeleteTab / AddTab).
    winome::TrayTaskbandSkipSet skips;
    auto alive_fn = [](uintptr_t h) { return h == 0x1001u || h == 0x1002u; };
    CHECK(skips.apply(2, 0x1001u, alive_fn));
    CHECK(skips.contains(0x1001u));
    CHECK(!skips.apply(2, 0x1001u, alive_fn));
    CHECK(skips.apply(1, 0x1001u, alive_fn));
    CHECK(!skips.contains(0x1001u));
  }

  // Stage 1 P0 tests: Dash per-monitor workspace isolation (Item 36), deferred
  // dynamic workspace prune flag (Item 33), and 150ms overview scroll cooldown (Item 38).
  {
    // Screen 2 window on ws 0 must be excluded from Screen 1 Dash when isolated.
    CHECK(!winome::should_include_dash_window_on_monitor(
        true, true, false, true, 0, 0, true, 0));
    // Same-monitor window on ws 0 is included.
    CHECK(winome::should_include_dash_window_on_monitor(
        true, true, true, true, 0, 0, true, 0));
    // Non-isolated Dash includes other-monitor windows.
    CHECK(winome::should_include_dash_window_on_monitor(
        false, false, false, true, 0, 0, true, 0));

    // Deferred dynamic workspace prune toggle.
    winome::ws::set_defer_dynamic_prune(true);
    CHECK(winome::ws::is_defer_dynamic_prune());
    winome::ws::set_defer_dynamic_prune(false);
    CHECK(!winome::ws::is_defer_dynamic_prune());

    // 150ms overview scroll cooldown matches App Grid.
    double accum = 0.0;
    CHECK(winome::resolve_workspace_scroll_step(1.0, 200000, &accum, 150000, 150000) == 1);
    CHECK(winome::resolve_workspace_scroll_step(1.0, 80000, &accum, 150000, 150000) == 0);
    CHECK(winome::resolve_workspace_scroll_step(1.0, 150000, &accum, 150000, 150000) == 1);
  }
}

void test_hook_watchdog_and_lockfree_ring() {
  // Lock-free SPSC ring FIFO, full backpressure, wraparound, and clear.
  winome::AtomicTriggerRing<int, 4> ring;
  int v = -1;
  CHECK(!ring.try_pop(&v));
  CHECK(ring.try_push(10));
  CHECK(ring.try_push(20));
  CHECK(ring.try_push(30));
  CHECK(!ring.try_push(40));  // capacity 4 holds 3 items (1 slot distinguishes full)
  CHECK(ring.try_pop(&v) && v == 10);
  CHECK(ring.try_push(40));
  CHECK(ring.try_pop(&v) && v == 20);
  CHECK(ring.try_pop(&v) && v == 30);
  CHECK(ring.try_pop(&v) && v == 40);
  CHECK(!ring.try_pop(&v));
  CHECK(ring.try_push(99));
  ring.clear();
  CHECK(!ring.try_pop(&v));

  // Freshly held keys (< threshold) do not trigger watchdog reset or reinstall.
  winome::HookWatchdogInput in{};
  in.now_tick = 5000;
  in.win_down = true;
  in.win_last_keydown_tick = 4500;
  auto out = winome::evaluate_hook_watchdog(in);
  CHECK(!out.reset_win);
  CHECK(!out.safe_to_reinstall);

  // Stuck un-injected Win keydown (> 2500ms without keyup/auto-repeat) resets & allows reinstall.
  in.now_tick = 7100;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(out.reset_win);
  CHECK(out.safe_to_reinstall);

  // Stuck injected Win key whose physical key is released (> 200ms) resets cleanly.
  in = {};
  in.now_tick = 8500;
  in.win_down = true;
  in.win_injected = true;
  in.win_physically_down = false;
  in.win_inject_tick = 8200;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(out.reset_win);
  CHECK(out.safe_to_reinstall);

  // Physically held injected Win key stays active.
  in.win_physically_down = true;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(!out.reset_win);
  CHECK(!out.safe_to_reinstall);

  // Stuck Esc / Alt+F2 / Win+Tab swallowed flags (> 1500ms) recover cleanly instead of
  // locking out the periodic WH_KEYBOARD_LL watchdog forever.
  in = {};
  in.now_tick = 12000;
  in.esc_swallowed = true;
  in.esc_swallow_tick = 10000;
  in.alt_f2_down = true;
  in.alt_f2_tick = 10000;
  in.swallowed_combo_vk = VK_TAB;
  in.combo_swallow_tick = 10000;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(out.clear_esc);
  CHECK(out.clear_alt_f2);
  CHECK(out.clear_combo);
  CHECK(out.safe_to_reinstall);

  // Healthy active low-level hooks should not be churned; silent/missing hooks reinstall.
  CHECK(winome::should_reinstall_ll_hook(false, 10000, 9990, 9900, 4000, 2500));
  CHECK(!winome::should_reinstall_ll_hook(true, 10000, 9000, 5000, 4000, 2500));
  CHECK(winome::should_reinstall_ll_hook(true, 15000, 9000, 5000, 4000, 2500));
  CHECK(!winome::should_reinstall_ll_hook(true, 15000, 9000, 14000, 4000, 2500));
  CHECK(winome::should_reinstall_ll_hook(true, 10000, 0, 5000, 4000, 2500));

  // Only visible, uncloaked Start/Search host windows count as open Start Menu.
  CHECK(winome::is_start_menu_window_active(true, 0, true, true));
  CHECK(!winome::is_start_menu_window_active(true, 1, true, true));
  CHECK(!winome::is_start_menu_window_active(true, 2, true, true));
  CHECK(!winome::is_start_menu_window_active(false, 0, true, true));
  CHECK(!winome::is_start_menu_window_active(true, 0, false, true));
  CHECK(!winome::is_start_menu_window_active(true, 0, true, false));
}

void test_overview_search_helpers() {
  // 1. Multi-term splitting (searchController.js getTermsForSearchString).
  {
    auto terms = winome::split_search_terms("   Visual   Studio  CODE  ");
    CHECK(terms.size() == 3);
    CHECK(terms[0] == "visual");
    CHECK(terms[1] == "studio");
    CHECK(terms[2] == "code");

    auto empty_terms = winome::split_search_terms("   \t  ");
    CHECK(empty_terms.empty());

    CHECK(winome::match_all_search_terms("visual studio code editor", terms));
    CHECK(!winome::match_all_search_terms("visual studio only", terms));
  }

  // 2. Pango Highlighter (misc/util.js Highlighter): XML escaping + case-insensitive <b>.
  {
    std::vector<std::string> terms = {"net", "and"};
    std::string hl = winome::highlight_search_terms_markup(
        "Network & Android <Test>", terms);
    CHECK(hl == "<b>Net</b>work &amp; <b>And</b>roid &lt;Test&gt;");

    // Overlapping/adjacent terms merge cleanly without nested <b> tags.
    std::vector<std::string> overlap = {"abc", "bcd"};
    std::string hl2 = winome::highlight_search_terms_markup("xxABCDyy", overlap);
    CHECK(hl2 == "xx<b>ABCD</b>yy");
  }

  // 3. Scientific, arithmetic, hex, and binary Calculator evaluator.
  {
    std::string res;
    CHECK(winome::try_eval_search_math("12*34", &res));
    CHECK(res == "408");

    CHECK(winome::try_eval_search_math("sqrt(144) + 2^3", &res));
    CHECK(res == "20");

    CHECK(winome::try_eval_search_math("(10 + 5) * 2 - 4 / 2", &res));
    CHECK(res == "28");

    CHECK(winome::try_eval_search_math("0xff", &res));
    CHECK(res == "255 (0xFF)");

    CHECK(winome::try_eval_search_math("0b1010", &res));
    CHECK(res == "10 (0xA)");

    CHECK(winome::try_eval_search_math("round(pi * 100)", &res));
    CHECK(res == "314");

    // Plain numbers without operator/function/radix and divide-by-zero must not match.
    CHECK(!winome::try_eval_search_math("2026", &res));
    CHECK(!winome::try_eval_search_math("10 / 0", &res));
    CHECK(!winome::try_eval_search_math("chrome", &res));
  }

  // 4. URL & File-path detection.
  {
    CHECK(winome::is_url_like_query("https://gnome.org"));
    CHECK(winome::is_url_like_query("github.com/GNOME/gnome-shell"));
    CHECK(winome::is_url_like_query("www.example.org"));
    CHECK(!winome::is_url_like_query("hello world"));
    CHECK(!winome::is_url_like_query("notepad"));

    CHECK(winome::is_path_like_query("C:\\Users\\Test"));
    CHECK(winome::is_path_like_query("D:/Projects"));
    CHECK(winome::is_path_like_query("~/Downloads"));
    CHECK(winome::is_path_like_query("%USERPROFILE%\\Desktop"));
    CHECK(!winome::is_path_like_query("settings"));
  }

  // 5. Dash workspace scope filtering (All Workspaces vs Current Workspace Only).
  {
    // Mode 1: All Workspaces (isolate=false).
    CHECK(winome::should_include_dash_window(false, true, 0, 0, true, 0));
    // Shell-cloaked (0x2) window on Workspace 2 MUST appear in All Workspaces mode.
    CHECK(winome::should_include_dash_window(false, true, 0, 1, false, 0x2u));
    // Suspended UWP (DWM_CLOAKED_APP = 0x1) or invalid desktop (-1) stays hidden.
    CHECK(!winome::should_include_dash_window(false, true, 0, 0, false, 0x1u));
    CHECK(!winome::should_include_dash_window(false, true, 0, -1, false, 0x2u));

    // Mode 2: Current Workspace Only (isolate=true).
    // On Workspace 1 (active=0): ws0 included, ws1 excluded (even if stale on_current=true).
    CHECK(winome::should_include_dash_window(true, true, 0, 0, true, 0));
    CHECK(!winome::should_include_dash_window(true, true, 0, 0, true, 0x1u));
    CHECK(!winome::should_include_dash_window(true, true, 0, 1, true, 0x2u));
    // After scrolling to Workspace 2 (active=1): ws1 included, ws0 excluded.
    CHECK(!winome::should_include_dash_window(true, true, 1, 0, false, 0x2u));
    CHECK(winome::should_include_dash_window(true, true, 1, 1, false, 0x2u));
    // Pinned-to-all-desktops window (window_desktop=-1, on_current=true, uncloaked).
    CHECK(winome::should_include_dash_window(true, true, 1, -1, true, 0));
  }

  // 6. Overview type-to-search & IME composition routing helpers.
  {
    CHECK(winome::is_overview_ime_activation_message(WM_IME_STARTCOMPOSITION, 0));
    CHECK(winome::is_overview_ime_activation_message(WM_IME_COMPOSITION, 0));
    CHECK(winome::is_overview_ime_activation_message(WM_KEYDOWN, VK_PROCESSKEY));
    CHECK(!winome::is_overview_ime_activation_message(WM_IME_SETCONTEXT, 0));
    CHECK(!winome::is_overview_ime_activation_message(WM_KEYDOWN, 'A'));
    CHECK(!winome::is_overview_ime_activation_message(WM_KEYUP, VK_PROCESSKEY));

    const GdkModifierType none = static_cast<GdkModifierType>(0);
    CHECK(winome::should_overview_capture_search_key(GDK_KEY_a, none, false, false));
    CHECK(winome::should_overview_capture_search_key(
        GDK_KEY_A, GDK_SHIFT_MASK, false, false));
    CHECK(winome::should_overview_capture_search_key(
        gdk_unicode_to_keyval(0x4E2D), none, false, false));
    CHECK(winome::should_overview_capture_search_key(
        GDK_KEY_v, GDK_CONTROL_MASK, false, false));
    CHECK(winome::should_overview_capture_search_key(
        GDK_KEY_space, none, true, false));
    CHECK(!winome::should_overview_capture_search_key(
        GDK_KEY_space, none, false, false));
    CHECK(!winome::should_overview_capture_search_key(
        GDK_KEY_Escape, none, false, false));
    CHECK(!winome::should_overview_capture_search_key(
        GDK_KEY_Return, none, false, false));
    CHECK(!winome::should_overview_capture_search_key(
        GDK_KEY_Tab, none, false, false));
    CHECK(!winome::should_overview_capture_search_key(
        GDK_KEY_f, GDK_CONTROL_MASK, false, false));
    CHECK(!winome::should_overview_capture_search_key(
        GDK_KEY_a, GDK_ALT_MASK, false, false));

    CHECK(winome::should_overview_consume_dormant_key(
        GDK_KEY_space, none, true, false, false));
    CHECK(winome::should_overview_consume_dormant_key(
        GDK_KEY_BackSpace, none, true, false, false));
    CHECK(winome::should_overview_consume_dormant_key(
        GDK_KEY_Delete, none, true, false, false));
    CHECK(!winome::should_overview_consume_dormant_key(
        GDK_KEY_a, none, true, false, false));
    CHECK(!winome::should_overview_consume_dormant_key(
        GDK_KEY_Tab, none, true, false, false));
    CHECK(!winome::should_overview_consume_dormant_key(
        GDK_KEY_space, none, false, false, false));
    CHECK(!winome::should_overview_consume_dormant_key(
        GDK_KEY_space, none, true, true, false));
    CHECK(!winome::should_overview_consume_dormant_key(
        GDK_KEY_BackSpace, none, true, false, true));
  }
}

void test_live_wallpaper_helpers() {
  // 1. Mode sanitization.
  CHECK(winome::sanitize_live_wallpaper_mode("live") == "live");
  CHECK(winome::sanitize_live_wallpaper_mode("snapshot") == "snapshot");
  CHECK(winome::sanitize_live_wallpaper_mode("off") == "off");
  CHECK(winome::sanitize_live_wallpaper_mode("") == "live");
  CHECK(winome::sanitize_live_wallpaper_mode("auto") == "live");

  // 2. Engine child window detection filter.
  const RECT mon{0, 0, 1920, 1080};
  const RECT full{0, 0, 1920, 1080};
  const RECT small{0, 0, 400, 300};
  const RECT off_mon{1920, 0, 3840, 1080};

  // Wallpaper Engine / Lively / Sucrose covering monitor -> accepted.
  CHECK(winome::is_live_wallpaper_candidate(L"WPWindow", L"wallpaper64.exe", full, mon, true));
  CHECK(winome::is_live_wallpaper_candidate(L"Chrome_WidgetWin_1", L"Lively.Player.exe", full, mon, true));
  CHECK(winome::is_live_wallpaper_candidate(L"SDL_app", L"Sucrose.Player.exe", full, mon, true));

  // Built-in shell / Explorer / WINOME / hidden / tiny / other-monitor -> rejected.
  CHECK(!winome::is_live_wallpaper_candidate(L"SHELLDLL_DefView", L"wallpaper64.exe", full, mon, true));
  CHECK(!winome::is_live_wallpaper_candidate(L"WorkerW", L"wallpaper64.exe", full, mon, true));
  CHECK(!winome::is_live_wallpaper_candidate(L"WPWindow", L"explorer.exe", full, mon, true));
  CHECK(!winome::is_live_wallpaper_candidate(L"WPWindow", L"winome.exe", full, mon, true));
  CHECK(!winome::is_live_wallpaper_candidate(L"WPWindow", L"", full, mon, true));
  CHECK(!winome::is_live_wallpaper_candidate(L"WPWindow", L"wallpaper64.exe", full, mon, false));
  CHECK(!winome::is_live_wallpaper_candidate(L"WPWindow", L"wallpaper64.exe", small, mon, true));
  CHECK(!winome::is_live_wallpaper_candidate(L"WPWindow", L"wallpaper64.exe", off_mon, mon, true));

  // 3. Multi-monitor WGC crop rect computation.
  // Single monitor: full texture.
  {
    RECT c = winome::compute_wgc_crop_rect(RECT{0, 0, 1920, 1080},
                                           RECT{0, 0, 1920, 1080}, 1920, 1080);
    CHECK(c.left == 0 && c.top == 0 && c.right == 1920 && c.bottom == 1080);
  }
  // Dual monitor with left secondary at [-1920, 0] and primary at [0, 0].
  {
    RECT host{-1920, 0, 1920, 1080};
    RECT c_prim = winome::compute_wgc_crop_rect(host, RECT{0, 0, 1920, 1080}, 3840, 1080);
    CHECK(c_prim.left == 1920 && c_prim.top == 0 && c_prim.right == 3840 && c_prim.bottom == 1080);
    RECT c_left = winome::compute_wgc_crop_rect(host, RECT{-1920, 0, 0, 1080}, 3840, 1080);
    CHECK(c_left.left == 0 && c_left.top == 0 && c_left.right == 1920 && c_left.bottom == 1080);
  }
  // Scaled texture (e.g. 2x backing texture vs logical host rect).
  {
    RECT c = winome::compute_wgc_crop_rect(RECT{0, 0, 1920, 1080},
                                           RECT{960, 0, 1920, 1080}, 3840, 2160);
    CHECK(c.left == 1920 && c.top == 0 && c.right == 3840 && c.bottom == 2160);
  }
}

void test_panel_overview_and_workspace_dots() {
  // 1. Upstream GNOME width-multiplier tiers.
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(1) - 3.625) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(2) - 3.625) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(3) - 3.25) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(5) - 3.25) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(6) - 2.75) < 1e-6);

  // 2. Continuous morphing preserves invariant total width (zero layout jitter).
  for (int count : {2, 3, 6}) {
    double base_total = 0.0;
    auto m0 = winome::compute_workspace_dot_metrics(count, 0.0, 8, 5, &base_total);
    CHECK(static_cast<int>(m0.size()) == count);
    CHECK(std::fabs(m0[0].expansion - 1.0) < 1e-6);
    CHECK(std::fabs(m0[0].opacity - 1.0) < 1e-6);
    CHECK(std::fabs(m0[0].draw_h - 8.0) < 1e-6);
    CHECK(std::fabs(m0[1].expansion - 0.0) < 1e-6);
    CHECK(std::fabs(m0[1].opacity - 0.5) < 1e-6);
    CHECK(std::fabs(m0[1].draw_h - 6.0) < 1e-6);  // 8 * 0.75

    for (double pos : {0.25, 0.5, 0.75, 1.0, static_cast<double>(count - 1)}) {
      double cur_total = 0.0;
      auto mc = winome::compute_workspace_dot_metrics(count, pos, 8, 5, &cur_total);
      CHECK(std::fabs(cur_total - base_total) < 1e-6);
    }
  }

  // Midpoint between workspace 0 and 1: symmetric expansion/opacity/size.
  {
    auto mid = winome::compute_workspace_dot_metrics(2, 0.5, 8, 5);
    CHECK(std::fabs(mid[0].expansion - 0.5) < 1e-6);
    CHECK(std::fabs(mid[1].expansion - 0.5) < 1e-6);
    CHECK(std::fabs(mid[0].opacity - 0.75) < 1e-6);
    CHECK(std::fabs(mid[1].opacity - 0.75) < 1e-6);
    CHECK(std::fabs(mid[0].slot_w - mid[1].slot_w) < 1e-6);
  }

  // 3. Top bar backdrop (#000000 <-> #222226) and #panelActivities pill alpha.
  {
    double r = 0, g = 0, b = 0, a = 0;
    // Desktop resting.
    winome::compute_panel_overview_colors(0.0, 0.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(r) < 1e-6 && std::fabs(g) < 1e-6 && std::fabs(b) < 1e-6);
    CHECK(std::fabs(a - 0.0) < 1e-6);

    // Desktop hovered.
    winome::compute_panel_overview_colors(0.0, 1.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(a - 0.17) < 1e-6);

    // Overview resting (#222226 = 34,34,38; alpha = 0.28).
    winome::compute_panel_overview_colors(1.0, 0.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(r - 34.0 / 255.0) < 1e-6);
    CHECK(std::fabs(g - 34.0 / 255.0) < 1e-6);
    CHECK(std::fabs(b - 38.0 / 255.0) < 1e-6);
    CHECK(std::fabs(a - 0.28) < 1e-6);

    // Overview hovered (alpha = 0.32).
    winome::compute_panel_overview_colors(1.0, 1.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(a - 0.32) < 1e-6);

    // Mid-transition (p=0.5, no hover): smooth midpoint.
    winome::compute_panel_overview_colors(0.5, 0.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(r - 17.0 / 255.0) < 1e-6);
    CHECK(std::fabs(b - 19.0 / 255.0) < 1e-6);
    CHECK(std::fabs(a - 0.14) < 1e-6);
  }

  // 4. Lockstep panel progress cadence (60fps on Cairo/DComp, coarse on blocking GL).
  {
    // Non-blocking renderer (default GskCairoRenderer + DComp): smooth per-frame.
    CHECK(winome::should_push_panel_overview_progress(0.05, 0.0, true, 0.032, false));
    CHECK(winome::should_push_panel_overview_progress(0.15, 0.05, false, 0.10, false));
    CHECK(winome::should_push_panel_overview_progress(0.32, 0.35, false, 0.08, false));
    CHECK(!winome::should_push_panel_overview_progress(1.0, 1.0, true, 0.032, false));
    CHECK(!winome::should_push_panel_overview_progress(1.0, 1.0, false, 1.0, false));
    CHECK(winome::should_push_panel_overview_progress(1.0, 0.99995, false, 1.0, false));

    // Blocking GL swap renderer: push frame 0, skip small mid-steps, push >=0.45 and end.
    CHECK(winome::should_push_panel_overview_progress(0.05, 0.0, true, 0.032, true));
    CHECK(!winome::should_push_panel_overview_progress(0.20, 0.05, false, 0.15, true));
    CHECK(winome::should_push_panel_overview_progress(0.52, 0.05, false, 0.35, true));
    CHECK(winome::should_push_panel_overview_progress(1.0, 0.90, false, 1.0, true));
  }
}

void test_wpn_notifications_and_wifi_bt_sorting() {
  // 1. WPN toast XML parsing + entity decoding + attribution skip.
  {
    const std::string xml =
        "<toast><visual><binding template=\"ToastGeneric\">"
        "<text>Antigravity &amp; Build</text>"
        "<text>Done &lt;OK&gt; &#x4E2D;&#65;</text>"
        "<text placement=\"attribution\">via Windows</text>"
        "<text>Line 2 &quot;ready&quot;</text>"
        "</binding></visual></toast>";
    std::string title, body;
    CHECK(winome::parse_wpn_toast_xml(xml, &title, &body));
    CHECK(title == "Antigravity & Build");
    CHECK(body == "Done <OK> \xE4\xB8\xAD" "A\nLine 2 \"ready\"");

    std::string empty_t, empty_b;
    CHECK(!winome::parse_wpn_toast_xml("<toast><visual/></toast>", &empty_t, &empty_b));
  }

  // 2. WPN handler PrimaryId -> friendly app name formatting.
  {
    CHECK(winome::friendly_app_name_from_wpn_id("electron.app.Antigravity") == "Antigravity");
    CHECK(winome::friendly_app_name_from_wpn_id(
              "Microsoft.OutlookForWindows_8wekyb3d8bbwe!Microsoft.OutlookforWindows") ==
          "Outlook");
    CHECK(winome::friendly_app_name_from_wpn_id("C:\\Program Files\\WeChat\\WeChat.exe") ==
          "WeChat");
    CHECK(winome::friendly_app_name_from_wpn_id("") == "Windows");
  }

  // 3. Wi-Fi network sorting: connected first, then signal descending, then SSID.
  {
    WinomeWifiNetwork nets[4] = {};
    std::strcpy(nets[0].ssid, "Bravo");
    nets[0].signal_quality = 80;
    nets[0].connected = FALSE;

    std::strcpy(nets[1].ssid, "Alpha");
    nets[1].signal_quality = 80;
    nets[1].connected = FALSE;

    std::strcpy(nets[2].ssid, "WeakHome");
    nets[2].signal_quality = 45;
    nets[2].connected = TRUE;

    std::strcpy(nets[3].ssid, "StrongCafe");
    nets[3].signal_quality = 95;
    nets[3].connected = FALSE;

    winome_wifi_sort_networks(nets, 4);
    CHECK(std::strcmp(nets[0].ssid, "WeakHome") == 0);
    CHECK(std::strcmp(nets[1].ssid, "StrongCafe") == 0);
    CHECK(std::strcmp(nets[2].ssid, "Alpha") == 0);
    CHECK(std::strcmp(nets[3].ssid, "Bravo") == 0);
  }

  // 4. Bluetooth device sorting: connected first, then paired, then nearby.
  {
    winome::BluetoothDevice devs[4] = {};
    std::strcpy(devs[0].name, "Nearby Speaker");
    devs[0].connected = false;
    devs[0].paired = false;

    std::strcpy(devs[1].name, "Paired Keyboard");
    devs[1].connected = false;
    devs[1].paired = true;

    std::strcpy(devs[2].name, "AirPods");
    devs[2].connected = true;
    devs[2].paired = true;

    std::strcpy(devs[3].name, "Alpha Mouse");
    devs[3].connected = false;
    devs[3].paired = true;

    winome::sort_bluetooth_devices(devs, 4);
    CHECK(std::strcmp(devs[0].name, "AirPods") == 0);
    CHECK(std::strcmp(devs[1].name, "Alpha Mouse") == 0);
    CHECK(std::strcmp(devs[2].name, "Paired Keyboard") == 0);
    CHECK(std::strcmp(devs[3].name, "Nearby Speaker") == 0);
  }

  // 5. Audio output device sorting: default first, then case-insensitive name order.
  {
    winome::AudioOutputDevice outs[4] = {};
    std::strcpy(outs[0].id, "id-2");
    std::strcpy(outs[0].name, "USB DAC");
    outs[0].is_default = false;

    std::strcpy(outs[1].id, "id-3");
    std::strcpy(outs[1].name, "bluetooth headphones");
    outs[1].is_default = false;

    std::strcpy(outs[2].id, "id-1");
    std::strcpy(outs[2].name, "Speakers (Realtek)");
    outs[2].is_default = true;

    std::strcpy(outs[3].id, "id-4");
    std::strcpy(outs[3].name, "HDMI Monitor");
    outs[3].is_default = false;

    winome::sort_audio_output_devices(outs, 4);
    CHECK(std::strcmp(outs[0].id, "id-1") == 0);
    CHECK(std::strcmp(outs[1].id, "id-3") == 0);
    CHECK(std::strcmp(outs[2].id, "id-4") == 0);
    CHECK(std::strcmp(outs[3].id, "id-2") == 0);
  }

  // 6. Bluetooth address formatting + invalid argument guards + live audio endpoint smoke test.
  {
    char formatted[32] = {};
    winome::format_bluetooth_address(0x001122AABBCCULL, formatted, sizeof(formatted), true);
    CHECK(std::strcmp(formatted, "00:11:22:AA:BB:CC") == 0);
    winome::format_bluetooth_address(0x001122AABBCCULL, formatted, sizeof(formatted), false);
    CHECK(std::strcmp(formatted, "001122AABBCC") == 0);

    CHECK(winome::is_bluetooth_device_paired(true, true, false));
    CHECK(winome::is_bluetooth_device_paired(true, false, false));
    CHECK(winome::is_bluetooth_device_paired(false, false, true));
    CHECK(!winome::is_bluetooth_device_paired(false, true, false));
    CHECK(!winome::is_bluetooth_device_paired(false, false, false));

    CHECK(!winome::set_default_audio_output_device(nullptr));
    CHECK(!winome::set_default_audio_output_device(""));
    CHECK(!winome::set_bluetooth_device_connected(0, true));
    CHECK(!winome::set_bluetooth_device_connected(0, false));

    winome::AudioOutputDevice live[16] = {};
    int count = winome::get_audio_output_devices(live, 16);
    CHECK(count >= 0 && count <= 16);
    int default_count = 0;
    for (int i = 0; i < count; ++i) {
      CHECK(live[i].id[0] != '\0');
      CHECK(live[i].name[0] != '\0');
      if (live[i].is_default) ++default_count;
    }
    CHECK(default_count <= 1);
  }
}

void test_power_modes_overlay_and_legacy() {
  const char* kBalanced = "381b4222-f694-41f0-9685-ff5bb260df2e";
  const char* kBalancedRand = "b9a9a03a-5b6d-40a4-8656-132d3c462975";
  const char* kLegacySaver = "a1841308-3541-4fab-bc81-f71556f20b4a";
  const char* kLegacyPerf = "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c";
  const char* kLegacyUltimate = "e9a42b02-d5df-448d-aa00-03f14749eb61";
  const char* kOverlaySaver = "961cc777-2547-4f9d-8174-7d86181b8a7a";
  const char* kOverlayNull = "00000000-0000-0000-0000-000000000000";
  const char* kOverlayBetterPerf = "3af9b8d9-7c97-431d-ad78-34a85fe439fb";
  const char* kOverlayBestPerf = "ded574b5-45a0-4f42-8737-46345c09c238";

  // 1. Modern Windows 10/11 Balanced base + overlay power modes.
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlaySaver) ==
        WINOME_POWER_SAVER);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlayNull) ==
        WINOME_POWER_BALANCED);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kBalanced) ==
        WINOME_POWER_BALANCED);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlayBestPerf) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlayBetterPerf) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kBalancedRand, kOverlayBestPerf) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, nullptr) ==
        WINOME_POWER_BALANCED);

  // 2. Explicit legacy non-Balanced schemes override null/balanced overlay.
  CHECK(winome_power_mode_from_guid_strings(kLegacySaver, kOverlayNull) ==
        WINOME_POWER_SAVER);
  CHECK(winome_power_mode_from_guid_strings(kLegacyPerf, kOverlayNull) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kLegacyUltimate, nullptr) ==
        WINOME_POWER_PERFORMANCE);

  // 3. Invalid base GUID returns sentinel; unknown OEM GUID falls back safely.
  CHECK(winome_power_mode_from_guid_strings("not-a-guid", kOverlayNull) ==
        WINOME_POWER_MODE_COUNT);
  CHECK(winome_power_mode_from_guid_strings(
            "11111111-2222-3333-4444-555555555555", nullptr) ==
        WINOME_POWER_BALANCED);

  // 4. Read-only host sanity: active mode is valid and all 3 modes have icons.
  WinomePowerMode active = winome_power_get_active();
  CHECK(active < WINOME_POWER_MODE_COUNT);
  CHECK(winome_power_mode_available(WINOME_POWER_BALANCED) == TRUE);
  CHECK(std::strcmp(winome_power_mode_icon(WINOME_POWER_SAVER),
                    "power-profile-power-saver-symbolic") == 0);
  CHECK(std::strcmp(winome_power_mode_icon(WINOME_POWER_BALANCED),
                    "power-profile-balanced-symbolic") == 0);
  CHECK(std::strcmp(winome_power_mode_icon(WINOME_POWER_PERFORMANCE),
                    "power-profile-performance-symbolic") == 0);
}

void test_notification_activation_xml_and_theme_modes() {
  // 1. Protocol toast XML parsing.
  {
    const std::string xml =
        "<toast launch=\"ms-settings:windowsupdate\" activationType=\"protocol\">"
        "<visual><binding template=\"ToastGeneric\">"
        "<text>Windows Update</text>"
        "<text>Restart required</text>"
        "</binding></visual></toast>";
    winome::WinomeSystemNotification parsed;
    CHECK(winome::parse_wpn_toast_xml_full(xml, &parsed));
    CHECK(parsed.title == "Windows Update");
    CHECK(parsed.body == "Restart required");
    CHECK(parsed.launch_args == "ms-settings:windowsupdate");
    CHECK(parsed.activation_type == "protocol");
    CHECK(parsed.url == "ms-settings:windowsupdate");
    CHECK(parsed.actions.empty());
  }

  // 2. Foreground toast with action buttons, entity unescaping, and filtering.
  {
    const std::string xml =
        "<toast launch=\"action=view&amp;id=42\" activationType=\"foreground\">"
        "<visual><binding template=\"ToastGeneric\">"
        "<text>Mail</text>"
        "<text>Check https://example.com/msg?a=1&amp;b=2.</text>"
        "</binding></visual>"
        "<actions>"
        "<action content=\"Open Link\" arguments=\"https://example.com/open\" activationType=\"protocol\"/>"
        "<action content=\"Reply\" arguments=\"reply=42\" activationType=\"foreground\"/>"
        "<action content=\"Snooze\" arguments=\"snooze\" activationType=\"system\"/>"
        "<action content=\"Settings\" arguments=\"cfg\" placement=\"contextMenu\"/>"
        "</actions></toast>";
    winome::WinomeSystemNotification parsed;
    CHECK(winome::parse_wpn_toast_xml_full(xml, &parsed));
    CHECK(parsed.launch_args == "action=view&id=42");
    CHECK(parsed.activation_type == "foreground");
    CHECK(parsed.url == "https://example.com/msg?a=1&b=2");
    CHECK(parsed.actions.size() == 2);
    CHECK(parsed.actions[0].label == "Open Link");
    CHECK(parsed.actions[0].arguments == "https://example.com/open");
    CHECK(parsed.actions[0].activation_type == "protocol");
    CHECK(parsed.actions[1].label == "Reply");
    CHECK(parsed.actions[1].arguments == "reply=42");
    CHECK(parsed.actions[1].activation_type == "foreground");
  }

  // 3. Protocol URI validation blocks unsafe schemes and non-URI launch args.
  CHECK(winome::is_safe_protocol_uri("https://gnome.org", ""));
  CHECK(winome::is_safe_protocol_uri("ms-settings:colors", ""));
  CHECK(winome::is_safe_protocol_uri("vscode://file/test", ""));
  CHECK(winome::is_safe_protocol_uri("myapp:open?id=1", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("file:///C:/Windows/win.ini", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("javascript:alert(1)", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("powershell:calc", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("conversationId=9813", "foreground"));

  // 4. Fine-grained App / System dark mode query works read-only.
  bool apps_dark = false;
  bool sys_dark = false;
  CHECK(winome::get_theme_modes(&apps_dark, &sys_dark));
}

void test_multi_monitor_interaction_helpers() {
  // 1. Multi-monitor hot-corner hit testing (primary, right-extended, left-negative).
  const winome::HotCornerMonitor mons[3] = {
      {reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1)), RECT{0, 0, 1920, 1080}},
      {reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2)), RECT{1920, 0, 3840, 1080}},
      {reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x3)), RECT{-1920, 100, 0, 1180}},
  };
  CHECK(winome::hot_corner_hit_test_monitors(0, 0, mons, 3, 5) == 0);
  CHECK(winome::hot_corner_hit_test_monitors(5, 5, mons, 3, 5) == 0);
  CHECK(winome::hot_corner_hit_test_monitors(6, 5, mons, 3, 5) == -1);
  CHECK(winome::hot_corner_hit_test_monitors(1920, 0, mons, 3, 5) == 1);
  CHECK(winome::hot_corner_hit_test_monitors(1924, 4, mons, 3, 5) == 1);
  CHECK(winome::hot_corner_hit_test_monitors(1926, 0, mons, 3, 5) == -1);
  CHECK(winome::hot_corner_hit_test_monitors(-1920, 100, mons, 3, 5) == 2);
  CHECK(winome::hot_corner_hit_test_monitors(-1915, 105, mons, 3, 5) == 2);
  CHECK(winome::hot_corner_hit_test_monitors(-1920, 99, mons, 3, 5) == -1);
  CHECK(winome::hot_corner_hit_test_monitors(0, 0, nullptr, 0, 5) == -1);

  // 2. Active monitor selection by pointer coordinates.
  const std::vector<RECT> rects = {
      RECT{0, 0, 1920, 1080},
      RECT{1920, 0, 3840, 1080},
      RECT{-1920, 100, 0, 1180},
  };
  CHECK(winome::select_monitor_index_for_point(rects, 500, 500) == 0);
  CHECK(winome::select_monitor_index_for_point(rects, 2500, 300) == 1);
  CHECK(winome::select_monitor_index_for_point(rects, -500, 600) == 2);
  CHECK(winome::select_monitor_index_for_point(rects, -500, 50) == -1);

  // 3. Popover positioning clamps inside secondary monitors (never snaps to primary).
  {
    const RECT right_mon{1920, 0, 3840, 1080};
    const RECT clock_anchor{2800, 0, 2960, 32};
    const POINT cal = winome::clamp_popover_origin_to_monitor(
        right_mon, 32, clock_anchor, 640, 420, true, 2, 12, 8);
    CHECK(cal.x == (2800 + 2960) / 2 - 320);
    CHECK(cal.y == 34);
    CHECK(cal.x >= right_mon.left + 8 && cal.x + 640 <= right_mon.right - 8);

    const RECT qs_anchor{3700, 0, 3840, 32};
    const POINT qs = winome::clamp_popover_origin_to_monitor(
        right_mon, 32, qs_anchor, 400, 500, false, 2, 12, 8);
    CHECK(qs.x == 3840 - 400 - 12);
    CHECK(qs.y == 34);
  }
  {
    const RECT left_mon{-1920, 0, 0, 1080};
    const RECT clock_anchor{-1020, 0, -900, 32};
    const POINT cal = winome::clamp_popover_origin_to_monitor(
        left_mon, 32, clock_anchor, 640, 420, true, 2, 12, 8);
    CHECK(cal.x == (-1020 + -900) / 2 - 320);
    CHECK(cal.y == 34);
    CHECK(cal.x >= left_mon.left + 8 && cal.x + 640 <= left_mon.right - 8);

    const POINT qs = winome::clamp_popover_origin_to_monitor(
        left_mon, 32, RECT{-120, 0, 0, 32}, 400, 500, false, 2, 12, 8);
    CHECK(qs.x == 0 - 400 - 12);
    CHECK(qs.y == 34);
  }

  // 4. Modal/Run dialog centering on extended monitor workareas.
  {
    const RECT ext_wa{1920, 32, 3840, 1080};
    const POINT centered = winome::center_rect_in_bounds(ext_wa, 420, 220, 0.5);
    CHECK(centered.x == 1920 + (1920 - 420) / 2);
    CHECK(centered.y == 32 + (1048 - 220) / 2);

    const POINT upper_third =
        winome::center_rect_in_bounds(ext_wa, 500, 140, 1.0 / 3.0);
    CHECK(upper_third.x == 1920 + (1920 - 500) / 2);
    CHECK(upper_third.y == 32 + static_cast<int>((1048 - 140) * (1.0 / 3.0)));
  }
}

void test_independent_per_monitor_workspace_engine() {
  // 1. Config roundtrip & sanitization for multi_monitor_workspace_mode.
  {
    winome::WinomeConfig cfg;
    CHECK(cfg.multi_monitor_workspace_mode == "independent");
    cfg.multi_monitor_workspace_mode = "primary_only";
    winome::WinomeConfig parsed;
    CHECK(winome::parse_config(winome::serialize_config(cfg), &parsed));
    CHECK(parsed.multi_monitor_workspace_mode == "primary_only");

    cfg.multi_monitor_workspace_mode = "span";
    CHECK(winome::parse_config(winome::serialize_config(cfg), &parsed));
    CHECK(parsed.multi_monitor_workspace_mode == "span");

    winome::WinomeConfig bad;
    CHECK(winome::parse_config("{\"multi_monitor_workspace_mode\":\"bogus\"}", &bad));
    CHECK(bad.multi_monitor_workspace_mode == "independent");
  }

  // 2. Core IndependentWorkspaceModel: Monitor 1 switching 1A -> 1B NEVER touches Monitor 2!
  constexpr uintptr_t kMon1 = 0x101;
  constexpr uintptr_t kMon2 = 0x202;
  constexpr uintptr_t kWin1A = 0xA001;
  constexpr uintptr_t kWin1B = 0xA002;
  constexpr uintptr_t kWin2A = 0xB001;
  constexpr uintptr_t kWin2B = 0xB002;

  winome::ws::IndependentWorkspaceModel model;
  model.ensure_monitor(kMon1);
  model.ensure_monitor(kMon2);
  model.reconcile({
      {kWin1A, kMon1, false},
      {kWin2A, kMon2, false},
  });
  CHECK(model.state_for(kMon1).active == 0 && model.state_for(kMon1).count == 2);
  CHECK(model.state_for(kMon2).active == 0 && model.state_for(kMon2).count == 2);

  // Place kWin1B on Monitor 1 workspace 1 (1B) and kWin2B on Monitor 2 workspace 1 (2B).
  auto mv1 = model.move_window(kWin1B, kMon1, 1);
  CHECK(mv1.size() == 1 && mv1[0].hwnd == kWin1B && mv1[0].native_desktop == 1);
  CHECK(model.state_for(kMon1).count == 3);  // dynamic trailing empty ws appended on Mon1
  CHECK(model.state_for(kMon2).count == 2);  // Mon2 untouched!

  auto mv2 = model.move_window(kWin2B, kMon2, 1);
  CHECK(mv2.size() == 1 && mv2[0].hwnd == kWin2B && mv2[0].native_desktop == 1);
  CHECK(model.state_for(kMon2).count == 3);

  // Switch Monitor 1: 1A (0) -> 1B (1). Must ONLY move kWin1A -> park(1) and kWin1B -> live(0).
  auto sw1 = model.switch_monitor(kMon1, 1);
  CHECK(model.state_for(kMon1).active == 1);
  CHECK(model.state_for(kMon2).active == 0);  // Monitor 2 stays on 2A!
  bool saw_1a_park = false, saw_1b_live = false, saw_mon2_touched = false;
  for (const auto& m : sw1) {
    if (m.hwnd == kWin1A && m.native_desktop == 1) saw_1a_park = true;
    if (m.hwnd == kWin1B && m.native_desktop == 0) saw_1b_live = true;
    if (m.hwnd == kWin2A || m.hwnd == kWin2B) saw_mon2_touched = true;
  }
  CHECK(saw_1a_park && saw_1b_live && !saw_mon2_touched);

  // Switch Monitor 2: 2A (0) -> 2B (1). Monitor 1 must stay on 1B and be untouched.
  auto sw2 = model.switch_monitor(kMon2, 1);
  CHECK(model.state_for(kMon1).active == 1);
  CHECK(model.state_for(kMon2).active == 1);
  bool saw_2a_park = false, saw_2b_live = false, saw_mon1_touched = false;
  for (const auto& m : sw2) {
    if (m.hwnd == kWin2A && m.native_desktop == 1) saw_2a_park = true;
    if (m.hwnd == kWin2B && m.native_desktop == 0) saw_2b_live = true;
    if (m.hwnd == kWin1A || m.hwnd == kWin1B) saw_mon1_touched = true;
  }
  CHECK(saw_2a_park && saw_2b_live && !saw_mon1_touched);

  // Reconcile dragging live window kWin1B from Monitor 1 onto Monitor 2:
  // adopts Monitor 2's active workspace (1).
  model.reconcile({
      {kWin1A, kMon1, true},
      {kWin1B, kMon2, false},
      {kWin2A, kMon2, true},
      {kWin2B, kMon2, false},
  });
  winome::ws::WindowPlacement wp{};
  CHECK(model.find_window(kWin1B, &wp) && wp.monitor == kMon2 && wp.workspace == 1);

  // Deterministic two-phase Z-order switch_monitor:
  // Phase 1 parks all outgoing workspace windows first; Phase 2 unparks
  // incoming workspace windows strictly back-to-front by z_order_ranks, with
  // @promote_hwnd forced last (topmost) regardless of unordered_map hash order.
  {
    winome::ws::IndependentWorkspaceModel zm;
    zm.ensure_monitor(kMon1);
    const uintptr_t out1 = 0x9001, out2 = 0x9002;
    const uintptr_t in_front = 0x9101, in_mid = 0x9102, in_back = 0x9103;
    zm.reconcile({{out1, kMon1, false}, {out2, kMon1, false}});
    zm.move_window(in_front, kMon1, 1);
    zm.move_window(in_mid, kMon1, 1);
    zm.move_window(in_back, kMon1, 1);

    std::unordered_map<uintptr_t, int> ranks = {
        {in_front, 0},
        {in_mid, 1},
        {in_back, 2},
    };
    auto m_z = zm.switch_monitor(kMon1, 1, 2000, &ranks, 0);
    CHECK(m_z.size() == 5);
    // First two must be outgoing parks (kParkingDesktop == 1).
    CHECK(m_z[0].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    CHECK(m_z[1].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    // Last three must be incoming kLiveDesktop (0) in back-to-front order.
    CHECK(m_z[2].native_desktop == winome::ws::IndependentWorkspaceModel::kLiveDesktop &&
          m_z[2].hwnd == in_back);
    CHECK(m_z[3].native_desktop == winome::ws::IndependentWorkspaceModel::kLiveDesktop &&
          m_z[3].hwnd == in_mid);
    CHECK(m_z[4].native_desktop == winome::ws::IndependentWorkspaceModel::kLiveDesktop &&
          m_z[4].hwnd == in_front);

    // Switch back to ws0 then to ws1 with promote_hwnd = in_back:
    // in_back must be moved VERY LAST (topmost), while in_mid still precedes in_front.
    (void)zm.switch_monitor(kMon1, 0, 2100);
    auto m_prom = zm.switch_monitor(kMon1, 1, 2200, &ranks, in_back);
    CHECK(m_prom.size() == 5);
    CHECK(m_prom[0].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    CHECK(m_prom[1].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    CHECK(m_prom[2].hwnd == in_mid);
    CHECK(m_prom[3].hwnd == in_front);
    CHECK(m_prom[4].hwnd == in_back);
  }

  // Rapid workspace-switch DWM cloak race protection:
  // After switch_monitor(kMon1, 1, t=1000) parks kWin1A (ws=0), Windows
  // applies DWM_CLOAKED_SHELL asynchronously (~15-60ms). A reconcile() call
  // with on_parking_desktop=false and is_foreground=false must NOT steal
  // kWin1A onto ws=1 (neither during the 800ms grace nor after it while
  // backgrounded), preventing bogus workspace 3 creation. Only an explicit
  // foreground activation after grace brings kWin1A onto the active workspace.
  {
    winome::ws::IndependentWorkspaceModel race_model;
    race_model.ensure_monitor(kMon1);
    race_model.reconcile({{kWin1A, kMon1, false, true}}, 1000);
    CHECK(race_model.state_for(kMon1).active == 0 &&
          race_model.state_for(kMon1).count == 2);

    auto moves = race_model.switch_monitor(kMon1, 1, 1000);
    CHECK(moves.size() == 1 && moves[0].hwnd == kWin1A &&
          moves[0].native_desktop == 1);
    CHECK(race_model.state_for(kMon1).active == 1);

    // 100ms later (inside 800ms grace), DWM still reports uncloaked even if
    // foreground transiently lags: must stay on workspace 0, count stays 2.
    race_model.reconcile({{kWin1A, kMon1, false, true}}, 1100);
    CHECK(race_model.window_workspace(kWin1A, kMon1) == 0);
    CHECK(race_model.state_for(kMon1).count == 2);

    // 1000ms later (after grace), background uncloaked sample must STILL NOT
    // steal kWin1A onto workspace 1.
    race_model.reconcile({{kWin1A, kMon1, false, false}}, 2000);
    CHECK(race_model.window_workspace(kWin1A, kMon1) == 0);
    CHECK(race_model.state_for(kMon1).count == 2);

    // After grace + user actually focuses kWin1A (is_foreground=true), pull it
    // onto active workspace 1.
    race_model.reconcile({{kWin1A, kMon1, false, true}}, 2000);
    CHECK(race_model.window_workspace(kWin1A, kMon1) == 1);
  }

  // Shutdown restore plan returns ALL parked windows (kWin1A and kWin2A) to Live Stage (0).
  auto restore = model.build_restore_all_to_live_moves();
  CHECK(restore.size() == 2);
  bool r_1a = false, r_2a = false;
  for (const auto& m : restore) {
    CHECK(m.native_desktop == 0);
    if (m.hwnd == kWin1A) r_1a = true;
    if (m.hwnd == kWin2A) r_2a = true;
  }
  CHECK(r_1a && r_2a);

  // 3. Simultaneous Secondary Overview geometry (1-workspace & multi-workspace).
  {
    const auto g1 = winome::compute_secondary_overview_geometry(1920, 1080, 32, 1, 1);
    CHECK(g1.full_box.left == 0 && g1.full_box.top == 32 &&
          g1.full_box.right == 1920 && g1.full_box.bottom == 1080);
    CHECK(g1.pill_rects.empty());
    CHECK(g1.picker_box.left > 0 && g1.picker_box.right < 1920);
    CHECK(g1.picker_box.top > 32 && g1.picker_box.bottom < 1080);
    const double expected_aspect = 1920.0 / 1048.0;
    const double actual_aspect =
        static_cast<double>(g1.picker_box.right - g1.picker_box.left) /
        static_cast<double>(g1.picker_box.bottom - g1.picker_box.top);
    CHECK(std::fabs(actual_aspect - expected_aspect) < 0.03);

    const auto g3 = winome::compute_secondary_overview_geometry(2560, 1440, 48, 2, 3);
    CHECK(g3.pill_rects.size() == 3);
    CHECK(g3.pill_rects[0].right < g3.pill_rects[1].left);
    CHECK(g3.pill_rects[1].right < g3.pill_rects[2].left);
    CHECK(g3.pill_rects[0].bottom < g3.picker_box.top);
    const RECT left_nb = winome::compute_secondary_workspace_box(g3, 0, 1);
    const RECT mid_nb = winome::compute_secondary_workspace_box(g3, 1, 1);
    const RECT right_nb = winome::compute_secondary_workspace_box(g3, 2, 1);
    CHECK(left_nb.right < mid_nb.left);
    CHECK(right_nb.left > mid_nb.right);
  }

  // 4. Multi-monitor Overview linked vs unlinked simultaneous dispatch & config.
  {
    winome::WinomeConfig cfg;
    CHECK(cfg.multi_monitor_overview_linked == false);  // default: unlinked simultaneous
    cfg.multi_monitor_overview_linked = true;
    winome::WinomeConfig parsed;
    CHECK(winome::parse_config(winome::serialize_config(cfg), &parsed));
    CHECK(parsed.multi_monitor_overview_linked == true);

    using Act = winome::OverviewDispatchAction;
    // Unlinked (default): open Mon1 -> OpenMain; open Mon2 while Mon1 open -> OpenSecondary!
    CHECK(winome::decide_multi_monitor_overview_action(
              false, false, kMon1, false, 0, false, false) == Act::OpenMain);
    CHECK(winome::decide_multi_monitor_overview_action(
              false, false, kMon2, true, kMon1, false, false) == Act::OpenSecondary);
    // Unlinked: toggle Mon2 while both open -> CloseSecondaryOnly (Mon1 stays open!).
    CHECK(winome::decide_multi_monitor_overview_action(
              false, true, kMon2, true, kMon1, true, true) == Act::CloseSecondaryOnly);
    // Unlinked: toggle Mon1 while both open -> CloseMainOnly (Mon2 stays open!).
    CHECK(winome::decide_multi_monitor_overview_action(
              false, true, kMon1, true, kMon1, false, true) == Act::CloseMainOnly);
    // Unlinked: open Mon1 again while Mon2 secondary still open -> OpenMain on Mon1!
    CHECK(winome::decide_multi_monitor_overview_action(
              false, true, kMon1, false, 0, false, true) == Act::OpenMain);
    // Linked (optional): open Mon1 -> OpenLinkedAll; toggle Mon2 -> CloseAll!
    CHECK(winome::decide_multi_monitor_overview_action(
              true, false, kMon1, false, 0, false, false) == Act::OpenLinkedAll);
    CHECK(winome::decide_multi_monitor_overview_action(
              true, true, kMon2, true, kMon1, true, true) == Act::CloseAll);
    CHECK(winome::decide_multi_monitor_overview_action(
              true, false, kMon2, true, kMon1, true, true) == Act::None);

    // CloseAll secondary-closing guard (never strands unlinked/orphan hosts):
    CHECK(winome::should_close_secondary_on_close_all(false, true, true));
    CHECK(winome::should_close_secondary_on_close_all(false, false, true));
    CHECK(winome::should_close_secondary_on_close_all(true, false, true));
    CHECK(!winome::should_close_secondary_on_close_all(true, true, true));
    CHECK(!winome::should_close_secondary_on_close_all(false, true, false));

    // Secondary Overview shows its own bottom Dash in Independent and Span modes.
    CHECK(winome::should_secondary_overview_show_dash(
        winome::ws::MultiMonitorWorkspaceMode::Independent));
    CHECK(!winome::should_secondary_overview_show_dash(
        winome::ws::MultiMonitorWorkspaceMode::PrimaryOnly));
    CHECK(winome::should_secondary_overview_show_dash(
        winome::ws::MultiMonitorWorkspaceMode::Span));

    const auto sec_no_dash = winome::compute_secondary_overview_geometry(
        1920, 1080, 32, 1, 2, 0);
    const auto sec_with_dash = winome::compute_secondary_overview_geometry(
        1920, 1080, 32, 1, 2, 100);
    CHECK(sec_with_dash.picker_box.bottom <= 1080 - 114);
    CHECK(sec_with_dash.picker_box.bottom < sec_no_dash.picker_box.bottom);
  }

  // 4b. Unified per-monitor Overview role, unified dispatch & OS primary sync math.
  {
    using Mode = winome::ws::MultiMonitorWorkspaceMode;
    // Search & App Grid are ALWAYS enabled on every monitor in every mode.
    // Dash & multi-workspace are enabled everywhere EXCEPT non-primary in PrimaryOnly.
    const auto r_ind_p = winome::resolve_monitor_overview_role(Mode::Independent, true);
    const auto r_ind_s = winome::resolve_monitor_overview_role(Mode::Independent, false);
    CHECK(r_ind_p.show_search && r_ind_p.allow_app_grid && r_ind_p.show_dash && r_ind_p.multi_workspace);
    CHECK(r_ind_s.show_search && r_ind_s.allow_app_grid && r_ind_s.show_dash && r_ind_s.multi_workspace);

    const auto r_span_p = winome::resolve_monitor_overview_role(Mode::Span, true);
    const auto r_span_s = winome::resolve_monitor_overview_role(Mode::Span, false);
    CHECK(r_span_p.show_search && r_span_p.allow_app_grid && r_span_p.show_dash && r_span_p.multi_workspace);
    CHECK(r_span_s.show_search && r_span_s.allow_app_grid && r_span_s.show_dash && r_span_s.multi_workspace);

    const auto r_po_p = winome::resolve_monitor_overview_role(Mode::PrimaryOnly, true);
    const auto r_po_s = winome::resolve_monitor_overview_role(Mode::PrimaryOnly, false);
    CHECK(r_po_p.show_search && r_po_p.allow_app_grid && r_po_p.show_dash && r_po_p.multi_workspace);
    CHECK(r_po_s.show_search && r_po_s.allow_app_grid && !r_po_s.show_dash && !r_po_s.multi_workspace);

    using UAct = winome::UnifiedOverviewAction;
    // Unlinked simultaneous: each monitor toggles independently without closing others.
    CHECK(winome::decide_unified_overview_action(false, false, false, false) == UAct::OpenMonitor);
    CHECK(winome::decide_unified_overview_action(false, false, false, true) == UAct::OpenMonitor);
    CHECK(winome::decide_unified_overview_action(false, false, true, true) == UAct::None);
    CHECK(winome::decide_unified_overview_action(false, true, false, true) == UAct::OpenMonitor);
    CHECK(winome::decide_unified_overview_action(false, true, true, true) == UAct::CloseMonitor);
    // Linked: opens all monitors together and closes all together.
    CHECK(winome::decide_unified_overview_action(true, false, false, false) == UAct::OpenAllLinked);
    CHECK(winome::decide_unified_overview_action(true, false, true, true) == UAct::None);
    CHECK(winome::decide_unified_overview_action(true, true, false, false) == UAct::OpenAllLinked);
    CHECK(winome::decide_unified_overview_action(true, true, true, true) == UAct::CloseAll);
    CHECK(winome::decide_unified_overview_action(true, true, false, true) == UAct::CloseAll);

    // Windows OS primary display coordinate re-origin math:
    // Case 1: 2 monitors side-by-side (Mon1 at 0,0; Mon2 at +1920,0) -> promote Mon2.
    std::vector<winome::DisplayPositionSpec> two_right = {
        {L"\\\\.\\DISPLAY1", 0, 0, 1920, 1080, true},
        {L"\\\\.\\DISPLAY2", 1920, 0, 1920, 1080, false},
    };
    CHECK(winome::compute_os_primary_display_positions(&two_right, L"\\\\.\\DISPLAY2"));
    CHECK(two_right[0].device_name == L"\\\\.\\DISPLAY1" && two_right[0].x == -1920 && two_right[0].y == 0 && !two_right[0].is_primary);
    CHECK(two_right[1].device_name == L"\\\\.\\DISPLAY2" && two_right[1].x == 0 && two_right[1].y == 0 && two_right[1].is_primary);

    // Case 2: 2 monitors with left-negative secondary (-2560, 120) -> promote Mon2.
    std::vector<winome::DisplayPositionSpec> two_left = {
        {L"\\\\.\\DISPLAY1", 0, 0, 1920, 1080, true},
        {L"\\\\.\\DISPLAY2", -2560, 120, 2560, 1440, false},
    };
    CHECK(winome::compute_os_primary_display_positions(&two_left, L"\\\\.\\DISPLAY2"));
    CHECK(two_left[0].x == 2560 && two_left[0].y == -120 && !two_left[0].is_primary);
    CHECK(two_left[1].x == 0 && two_left[1].y == 0 && two_left[1].is_primary);

    // Case 3: 3 monitors L-shaped -> promote DISPLAY3, exact relative offsets preserved.
    std::vector<winome::DisplayPositionSpec> three_l = {
        {L"\\\\.\\DISPLAY1", 0, 0, 1920, 1080, true},
        {L"\\\\.\\DISPLAY2", 1920, 0, 1920, 1080, false},
        {L"\\\\.\\DISPLAY3", 1920, -1080, 1920, 1080, false},
    };
    CHECK(winome::compute_os_primary_display_positions(&three_l, L"\\\\.\\DISPLAY3"));
    CHECK(three_l[0].x == -1920 && three_l[0].y == 1080 && !three_l[0].is_primary);
    CHECK(three_l[1].x == 0 && three_l[1].y == 1080 && !three_l[1].is_primary);
    CHECK(three_l[2].x == 0 && three_l[2].y == 0 && three_l[2].is_primary);

    // Unknown device returns false cleanly.
    CHECK(!winome::compute_os_primary_display_positions(&three_l, L"\\\\.\\DISPLAY99"));
    CHECK(!winome::compute_os_primary_display_positions(&three_l, L""));

    // Stale desktop echo guard: suppresses delayed pre-switch poll echoing
    // `from` within 350ms, but NEVER blocks genuine switches to another desktop
    // or switches after the grace window (fixing Span + linked overview desync).
    CHECK(winome::should_ignore_stale_desktop_echo(0, 0, 1, 150000));
    CHECK(winome::should_ignore_stale_desktop_echo(1, 1, 2, 349999));
    CHECK(!winome::should_ignore_stale_desktop_echo(2, 0, 1, 100000));
    CHECK(!winome::should_ignore_stale_desktop_echo(0, 0, 1, 350000));
    CHECK(!winome::should_ignore_stale_desktop_echo(0, 0, 1, 650000));
    CHECK(!winome::should_ignore_stale_desktop_echo(0, -1, -1, 50000));
    CHECK(!winome::should_ignore_stale_desktop_echo(1, 1, 1, 50000));

    // Snappy discrete wheel vs accumulated smooth touchpad workspace scroll:
    double accum = 0.0;
    // Discrete wheel notch responds immediately after 35ms (was 150ms).
    CHECK(winome::resolve_workspace_scroll_step(1.0, 40000, &accum) == 1);
    CHECK(winome::resolve_workspace_scroll_step(-1.0, 50000, &accum) == -1);
    // Microswitch bounce <35ms is suppressed.
    CHECK(winome::resolve_workspace_scroll_step(1.0, 20000, &accum) == 0);
    // Smooth touchpad accumulates fractional deltas and cools down for 90ms.
    accum = 0.0;
    CHECK(winome::resolve_workspace_scroll_step(0.4, 200000, &accum) == 0);
    CHECK(winome::resolve_workspace_scroll_step(0.4, 100000, &accum) == 0);
    CHECK(winome::resolve_workspace_scroll_step(0.3, 100000, &accum) == 1);
    // Inertia tail within 90ms after a smooth step is ignored.
    CHECK(winome::resolve_workspace_scroll_step(0.5, 40000, &accum) == 0);
    // Direction reversal resets stale accumulator cleanly.
    accum = 0.6;
    CHECK(winome::resolve_workspace_scroll_step(-0.6, 120000, &accum) == 0);
    CHECK(winome::resolve_workspace_scroll_step(-0.5, 120000, &accum) == -1);
    // Custom 150ms cooldown (used by top-panel Activities and App Grid paging).
    CHECK(winome::resolve_workspace_scroll_step(1.0, 100000, &accum, 150000, 150000) == 0);
    CHECK(winome::resolve_workspace_scroll_step(1.0, 160000, &accum, 150000, 150000) == 1);
  }

  // 5. Cross-monitor window drop geometry & IndependentWorkspaceModel transfer.
  {
    const RECT mon1_rc{0, 0, 1920, 1080};
    const RECT mon2_work{-1920, 32, 0, 1080};  // left-side monitor with negative X + panel
    const RECT src_win{200, 140, 1000, 740};   // 800x600 window on Mon1

    // 5a. Drop onto closed-overview monitor at exact cursor drop point (clamped inside workarea).
    const RECT at_pt = winome::ws::compute_cross_monitor_window_rect(
        src_win, mon1_rc, mon2_work, POINT{-1850, 40}, true);
    CHECK(at_pt.left >= mon2_work.left);
    CHECK(at_pt.top >= mon2_work.top);
    CHECK(at_pt.right <= mon2_work.right);
    CHECK(at_pt.bottom <= mon2_work.bottom);
    CHECK((at_pt.right - at_pt.left) == 800);
    CHECK((at_pt.bottom - at_pt.top) == 600);

    // 5b. Drop onto open-overview monitor (proportional mapping, oversized window shrinks to fit).
    const RECT huge_win{0, 0, 3000, 2000};
    const RECT small_work{1920, 32, 3200, 752};  // 1280x720 below panel
    const RECT mapped = winome::ws::compute_cross_monitor_window_rect(
        huge_win, mon1_rc, small_work, POINT{2500, 400}, false);
    CHECK(mapped.left >= small_work.left && mapped.right <= small_work.right);
    CHECK(mapped.top >= small_work.top && mapped.bottom <= small_work.bottom);
    CHECK((mapped.right - mapped.left) <= 1280);
    CHECK((mapped.bottom - mapped.top) <= 720);

    // 5c. IndependentWorkspaceModel cross-monitor move (Screen 1 ws B -> Screen 2 ws A).
    winome::ws::IndependentWorkspaceModel xm;
    constexpr uintptr_t kW1Base = 0x5100;
    constexpr uintptr_t kW1 = 0x5101;
    constexpr uintptr_t kW1Keep = 0x5102;
    constexpr uintptr_t kW2 = 0x5201;
    xm.reconcile({{kW1Base, kMon1, false},
                  {kW1, kMon1, false},
                  {kW1Keep, kMon1, false},
                  {kW2, kMon2, false}});
    // Keep kW1Base on Mon1 ws 0 (A), put kW1 + kW1Keep on Mon1 ws 1 (B, active).
    xm.move_window(kW1, kMon1, 1);
    xm.move_window(kW1Keep, kMon1, 1);
    xm.switch_monitor(kMon1, 1);
    CHECK(xm.state_for(kMon1).active == 1);
    CHECK(xm.state_for(kMon2).active == 0);
    // Drag kW1 from Mon1 ws 1 directly into Mon2 ws 0 (Mon2's active workspace):
    const auto xmoves = xm.move_window(kW1, kMon2, 0);
    CHECK(xm.window_workspace(kW1, kMon2) == 0);
    // Mon2 ws 0 is active, so kW1 must be on Live Stage (native desktop 0).
    CHECK(xmoves.size() == 1 && xmoves[0].hwnd == kW1 &&
          xmoves[0].native_desktop == 0);
    // Mon1 still has kW1Base on ws 0 and kW1Keep on ws 1, so Mon1 stays on active = 1.
    CHECK(xm.state_for(kMon1).active == 1);
    // Drag kW1 from Mon2 ws 0 into Mon1 ws 0 while Mon1 active is 1 -> parked (desktop 1).
    const auto xmoves2 = xm.move_window(kW1, kMon1, 0);
    CHECK(xm.window_workspace(kW1, kMon1) == 0);
    CHECK(xmoves2.size() == 1 && xmoves2[0].hwnd == kW1 &&
          xmoves2[0].native_desktop == 1);
    // Dragging the last remaining window kW1Keep out of Mon1 ws 1 -> Mon2 ws 0
    // prunes Mon1's extra trailing workspace (count 3 -> 2: ws 0 occupied + ws 1 empty).
    CHECK(xm.state_for(kMon1).count == 3);
    xm.move_window(kW1Keep, kMon2, 0);
    CHECK(xm.state_for(kMon1).count == 2);
  }
}

void test_diagnostics_zip_export() {
  wchar_t tmp_base[MAX_PATH] = {};
  CHECK(GetTempPathW(MAX_PATH, tmp_base) > 0);
  std::wstring root = std::wstring(tmp_base) + L"winome-diag-test-" +
                      std::to_wstring(GetCurrentProcessId());
  std::wstring crashes = root + L"\\crashes";
  CreateDirectoryW(root.c_str(), nullptr);
  CreateDirectoryW(crashes.c_str(), nullptr);

  auto write_raw = [](const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      DWORD w = 0;
      WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &w, nullptr);
      CloseHandle(h);
    }
  };

  std::string sample_log;
  for (int i = 0; i < 40; ++i)
    sample_log += "[2026-11-24 23:30:00.000] [ws] independent switch ok line=" +
                  std::to_string(i) + "\n";
  write_raw(root + L"\\winome.log", sample_log);
  write_raw(root + L"\\config.json", "{\"language\":\"zh\",\"multi_monitor_workspace_mode\":\"independent\"}\n");
  write_raw(root + L"\\last-crash.json", "{\"reason\":\"test\"}\n");
  write_raw(crashes + L"\\dump-1.dmp", std::string(512, 'A'));
  write_raw(crashes + L"\\dump-2.dmp", std::string(512, 'B'));
  write_raw(crashes + L"\\dump-3.dmp", std::string(512, 'C'));

  const std::wstring zip_path = root + L"\\out.zip";
  winome::DiagnosticsExportOptions opts{};
  opts.data_dir = root;
  opts.output_zip_path = zip_path;
  opts.extra_summary_text = "UnitTestSummary=1";
  opts.extra_files.push_back({"debug/extra.txt", "hello-extra-payload"});
  opts.max_crash_dumps = 2;
  opts.flush_stdio = false;

  const auto res = winome::export_diagnostics_bundle(opts);
  CHECK(res.ok);
  // Expect: winome.log, config.json, last-crash.json, 2 dumps, debug/extra.txt, system-info.txt = 7 entries.
  CHECK(res.file_count == 7);
  CHECK(res.uncompressed_bytes > 0);
  CHECK(res.compressed_bytes > 0);
  CHECK(res.compressed_bytes < res.uncompressed_bytes);

  // Read back zip bytes and verify PKZIP Local File Headers, EOCD, CRC32 & raw Deflate round-trip.
  std::vector<uint8_t> raw;
  {
    HANDLE h = CreateFileW(zip_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      GetFileSizeEx(h, &sz);
      raw.resize(static_cast<size_t>(sz.QuadPart));
      DWORD got = 0;
      ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr);
      CloseHandle(h);
    }
  }
  CHECK(raw.size() > 64);

  auto rd16 = [&](size_t off) -> uint16_t {
    return static_cast<uint16_t>(raw[off] | (raw[off + 1] << 8));
  };
  auto rd32 = [&](size_t off) -> uint32_t {
    return static_cast<uint32_t>(raw[off]) |
           (static_cast<uint32_t>(raw[off + 1]) << 8) |
           (static_cast<uint32_t>(raw[off + 2]) << 16) |
           (static_cast<uint32_t>(raw[off + 3]) << 24);
  };

  // Verify EOCD at end of archive.
  CHECK(rd32(raw.size() - 22) == 0x06054b50u);
  CHECK(rd16(raw.size() - 12) == 7u);

  // Walk Local File Headers and inflate logs/winome.log + system-info.txt.
  size_t pos = 0;
  int found_entries = 0;
  int dump_entries = 0;
  bool verified_log = false;
  bool verified_sysinfo = false;
  while (pos + 30 <= raw.size() && rd32(pos) == 0x04034b50u) {
    const uint16_t method = rd16(pos + 8);
    const uint32_t expected_crc = rd32(pos + 14);
    const uint32_t comp_sz = rd32(pos + 18);
    const uint32_t uncomp_sz = rd32(pos + 22);
    const uint16_t name_len = rd16(pos + 26);
    const uint16_t extra_len = rd16(pos + 28);
    const std::string name(reinterpret_cast<const char*>(raw.data() + pos + 30),
                           name_len);
    const size_t data_off = pos + 30 + name_len + extra_len;
    CHECK(data_off + comp_sz <= raw.size());

    std::string decoded;
    if (method == 0) {
      decoded.assign(reinterpret_cast<const char*>(raw.data() + data_off), comp_sz);
    } else {
      CHECK(method == 8);
      decoded.resize(uncomp_sz);
      z_stream zs{};
      CHECK(inflateInit2(&zs, -MAX_WBITS) == Z_OK);
      zs.next_in = const_cast<Bytef*>(raw.data() + data_off);
      zs.avail_in = comp_sz;
      zs.next_out = reinterpret_cast<Bytef*>(decoded.data());
      zs.avail_out = uncomp_sz;
      CHECK(inflate(&zs, Z_FINISH) == Z_STREAM_END);
      inflateEnd(&zs);
    }
    const uint32_t actual_crc = static_cast<uint32_t>(
        crc32(crc32(0L, Z_NULL, 0),
              reinterpret_cast<const Bytef*>(decoded.data()),
              static_cast<uInt>(decoded.size())));
    CHECK(actual_crc == expected_crc);

    if (name == "logs/winome.log") {
      CHECK(decoded == sample_log);
      verified_log = true;
    } else if (name == "system-info.txt") {
      CHECK(decoded.find("UnitTestSummary=1") != std::string::npos);
      CHECK(decoded.find(WINOME_VERSION) != std::string::npos);
      verified_sysinfo = true;
    } else if (name.rfind("crashes/", 0) == 0 && name.find(".dmp") != std::string::npos) {
      ++dump_entries;
    }

    pos = data_off + comp_sz;
    ++found_entries;
  }
  CHECK(found_entries == 7);
  CHECK(dump_entries == 2);
  CHECK(verified_log);
  CHECK(verified_sysinfo);

  DeleteFileW(zip_path.c_str());
  DeleteFileW((root + L"\\winome.log").c_str());
  DeleteFileW((root + L"\\config.json").c_str());
  DeleteFileW((root + L"\\last-crash.json").c_str());
  DeleteFileW((crashes + L"\\dump-1.dmp").c_str());
  DeleteFileW((crashes + L"\\dump-2.dmp").c_str());
  DeleteFileW((crashes + L"\\dump-3.dmp").c_str());
  RemoveDirectoryW(crashes.c_str());
  RemoveDirectoryW(root.c_str());
}

}  // namespace

namespace {
constexpr const wchar_t* kTestGuardProp = L"WINOME_TestGuardOrigProc";
int g_test_guard_calls = 0;

LRESULT CALLBACK test_guarded_subclass_proc(HWND hwnd,
                                            UINT msg,
                                            WPARAM wParam,
                                            LPARAM lParam) {
  ++g_test_guard_calls;
  WNDPROC orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kTestGuardProp));
  if (msg == WM_NCDESTROY) {
    RemovePropW(hwnd, kTestGuardProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR>(test_guarded_subclass_proc)) {
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
      }
      return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }
  }
  return orig != nullptr ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void install_guarded_test_subclass(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) ||
      GetPropW(hwnd, kTestGuardProp) != nullptr) {
    return;
  }
  WNDPROC cur = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != test_guarded_subclass_proc) {
    SetPropW(hwnd, kTestGuardProp, reinterpret_cast<HANDLE>(cur));
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(test_guarded_subclass_proc));
  }
}
}  // namespace

void test_overlay_wndproc_chaining_no_recursion() {
  HWND hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"winome-test-overlay",
      WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME, 0, 0, 64, 64,
      nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  CHECK(hwnd != nullptr);
  if (hwnd == nullptr)
    return;

  // Apply harden_shell_overlay_hwnd + guarded secondary subclass twice (mirroring
  // on_realize + relayout): the second pass must be an idempotent no-op with zero cycle.
  winome::harden_shell_overlay_hwnd(hwnd);
  install_guarded_test_subclass(hwnd);
  winome::harden_shell_overlay_hwnd(hwnd);
  install_guarded_test_subclass(hwnd);

  g_test_guard_calls = 0;
  const LRESULT len = SendMessageW(hwnd, WM_GETTEXTLENGTH, 0, 0);
  CHECK(len >= 0);
  CHECK(g_test_guard_calls == 1);

  // SC_MINIMIZE must be swallowed cleanly without recursion.
  g_test_guard_calls = 0;
  const LRESULT min_res = SendMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
  CHECK(min_res == 0);
  CHECK(IsIconic(hwnd) == FALSE);
  CHECK(g_test_guard_calls == 1);

  CHECK(DestroyWindow(hwnd) != FALSE);
}

void test_popover_occupies_top_band() {
  // Active open popover always occupies the topmost band.
  CHECK(winome::popover_occupies_top_band(true, false, false));
  CHECK(winome::popover_occupies_top_band(true, false, true));
  CHECK(winome::popover_occupies_top_band(true, true, true));

  // Mid-fade popover still visible must stay above panel/overview so clicking
  // empty space in Overview does not let Overview bury the fading menu.
  CHECK(winome::popover_occupies_top_band(false, true, true));

  // Hidden fading or idle popovers do not occupy the top band.
  CHECK(!winome::popover_occupies_top_band(false, true, false));
  CHECK(!winome::popover_occupies_top_band(false, false, true));
  CHECK(!winome::popover_occupies_top_band(false, false, false));
}

void test_p1_p2_theming_accent_and_vd_abi() {
  // P1: Accent CSS generation, selector coverage, and WCAG contrast threshold.
  const std::string blue_css = winome_shell_build_accent_override_css(0x1A5FB4u);
  CHECK(blue_css.find("rgb(26, 95, 180)") != std::string::npos);
  CHECK(blue_css.find("rgb(44, 113, 198)") != std::string::npos);
  CHECK(blue_css.find("rgb(10, 79, 164)") != std::string::npos);
  CHECK(blue_css.find("color: #ffffff;") != std::string::npos);
  CHECK(blue_css.find(".quick-toggle:checked") != std::string::npos);
  CHECK(blue_css.find(".quick-toggle-has-menu .quick-toggle-menu-button:checked") !=
        std::string::npos);
  CHECK(blue_css.find(".quick-menu-toggle") == std::string::npos);
  CHECK(blue_css.find(".quick-toggle-has-menu:checked .quick-toggle-separator") !=
        std::string::npos);
  // Checked split-button separator must be an opaque accent-mixed rgb(...)
  // matching st-mix(fg, accent, 30%), never a translucent rgba(...) that bleeds
  // the dark popover background through as an unthemed gray seam.
  CHECK(blue_css.find(
            ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
            "  background-color: rgb(95, 143, 203);\n}") != std::string::npos);
  CHECK(blue_css.find("rgba(255, 255, 255, 0.30)") == std::string::npos);
  CHECK(blue_css.find(".quick-toggle-menu .header .icon.active") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_accent_color rgb(26, 95, 180);") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_focus_ring rgba(") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_focus_ring_strong rgba(26, 95, 180, 0.850);") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_focus_ring_subtle rgba(26, 95, 180, 0.350);") !=
        std::string::npos);
  CHECK(blue_css.find(".icon-button:focus") != std::string::npos);
  CHECK(blue_css.find(".calendar .calendar-day.calendar-today") !=
        std::string::npos);
  CHECK(blue_css.find(".workspace-thumbnail-indicator") != std::string::npos);
  CHECK(blue_css.find(".app-grid-drop-indicator") != std::string::npos);
  // GTK4 CSS does not support `!important`; verify it never leaks into dynamic
  // accent CSS and that GtkCssProvider parses the generated rules cleanly.
  CHECK(blue_css.find("!important") == std::string::npos);
  {
    GtkCssProvider* provider = gtk_css_provider_new();
    int parse_errors = 0;
    g_signal_connect(
        provider, "parsing-error",
        G_CALLBACK(+[](GtkCssProvider*, GtkCssSection*, const GError*,
                       gpointer ud) { ++(*static_cast<int*>(ud)); }),
        &parse_errors);
    gtk_css_provider_load_from_string(provider, blue_css.c_str());
    CHECK(parse_errors == 0);
    g_object_unref(provider);
  }

  const std::string bright_css = winome_shell_build_accent_override_css(0xF6D32Du);
  CHECK(bright_css.find("rgb(246, 211, 45)") != std::string::npos);
  CHECK(bright_css.find("color: #1c1c1f;") != std::string::npos);
  CHECK(bright_css.find(
            ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
            "  background-color: rgb(181, 156, 41);\n}") != std::string::npos);

  // Dark auto-colorized accents (#282055 / #5C1C18) are lifted in dark mode
  // while preserving hue so active pills & sliders stay clearly visible.
  const uint32_t lifted_indigo =
      winome_shell_adapt_accent_for_theme(0x282055u, /*light_mode=*/false);
  const int li_r = static_cast<int>((lifted_indigo >> 16) & 0xFFu);
  const int li_g = static_cast<int>((lifted_indigo >> 8) & 0xFFu);
  const int li_b = static_cast<int>(lifted_indigo & 0xFFu);
  CHECK(li_b > li_r && li_r > li_g);  // preserves indigo hue
  CHECK(li_b >= 150);                 // lifted well above dark #2d2d30 surface
  const uint32_t lifted_crimson =
      winome_shell_adapt_accent_for_theme(0x5C1C18u, /*light_mode=*/false);
  const int lc_r = static_cast<int>((lifted_crimson >> 16) & 0xFFu);
  const int lc_g = static_cast<int>((lifted_crimson >> 8) & 0xFFu);
  const int lc_b = static_cast<int>(lifted_crimson & 0xFFu);
  CHECK(lc_r > lc_g && lc_r > lc_b);  // preserves crimson hue
  CHECK(lc_r >= 170);                 // legible on dark surface
  // Mid-tone accent (#E74856) remains faithful in dark mode.
  CHECK(winome_shell_adapt_accent_for_theme(0xE74856u, false) == 0xE74856u);

  // P2.1: External window titlebar dark-mode policy across dark/light/auto.
  CHECK(!winome::resolve_window_theming_dark_mode(false, "dark", false));
  CHECK(!winome::resolve_window_theming_dark_mode(false, "auto", false));
  CHECK(winome::resolve_window_theming_dark_mode(true, "dark", false));
  CHECK(winome::resolve_window_theming_dark_mode(true, "dark", true));
  CHECK(!winome::resolve_window_theming_dark_mode(true, "light", false));
  CHECK(!winome::resolve_window_theming_dark_mode(true, "light", true));
  CHECK(winome::resolve_window_theming_dark_mode(true, "auto", false));
  CHECK(!winome::resolve_window_theming_dark_mode(true, "auto", true));

  // P2.2: Multi-version Windows 10 & Windows 11 Virtual Desktop COM ABI selection.
  const auto c24 = winome::vd::com_abi_candidates_for_build(26100);
  CHECK(c24.size() == 1);
  CHECK(std::string(c24[0].name) == "win11-24h2");
  CHECK(!c24[0].has_hmonitor_param);
  CHECK(c24[0].get_desktops == 7);
  CHECK(c24[0].switch_desktop == 9);
  CHECK(c24[0].create_desktop == 11);
  CHECK(c24[0].remove_desktop == 13);
  CHECK(c24[0].can_manage_desktops);

  const auto c23 = winome::vd::com_abi_candidates_for_build(22631);
  CHECK(c23.size() == 2);
  CHECK(std::string(c23[0].name) == "win11-23h2");
  CHECK(!c23[0].has_hmonitor_param);
  CHECK(c23[0].create_desktop == 10);
  CHECK(c23[0].remove_desktop == 12);
  CHECK(std::string(c23[1].name) == "win11-21h2");
  CHECK(c23[1].has_hmonitor_param);
  CHECK(c23[1].get_desktops == 8);
  CHECK(c23[1].switch_desktop == 10);
  CHECK(c23[1].remove_desktop == 13);

  const auto c21 = winome::vd::com_abi_candidates_for_build(22000);
  CHECK(c21.size() == 2);
  CHECK(std::string(c21[0].name) == "win11-21h2");
  CHECK(c21[0].has_hmonitor_param);
  CHECK(std::string(c21[1].name) == "win11-23h2");

  const auto c10 = winome::vd::com_abi_candidates_for_build(19045);
  CHECK(c10.size() == 1);
  CHECK(std::string(c10[0].name) == "win10");
  CHECK(!c10[0].has_hmonitor_param);
  CHECK(c10[0].move_desktop == -1);
  CHECK(c10[0].create_desktop == 10);
  CHECK(c10[0].remove_desktop == 11);
  CHECK(c10[0].can_manage_desktops);

  const auto c_unknown = winome::vd::com_abi_candidates_for_build(0);
  CHECK(c_unknown.size() == 3);
  for (const auto& prof : c_unknown)
    CHECK(!prof.can_manage_desktops);

  const auto c_ancient = winome::vd::com_abi_candidates_for_build(14393);
  CHECK(c_ancient.empty());

  // Slideshow restoration policy after virtual desktop switches.
  CHECK(winome::vd::should_restore_slideshow_after_switch(true, 2, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 2, true));
  CHECK(winome::vd::should_restore_slideshow_after_switch(true, 2, true, true));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(false, 2, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(false, 2, true, true));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 0, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 0, true, true));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 1, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 3, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, -1, false));

  // Plan A + Phase 5 (P5-2): Single-monitor Independent workspace policy,
  // auto Slideshow promotion, AND Pure WINOME Software fallback whenever native
  // Windows VD COM is unavailable or tripped (never disable virtual desktops!).
  using winome::ws::MultiMonitorWorkspaceMode;
  using winome::ws::WorkspaceBackend;
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Independent, 1, false, true) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 1, false, false) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::PrimaryOnly, 2, false, false) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_backend(false, false) ==
        WorkspaceBackend::PureWinomeSoftware);
  CHECK(winome::ws::resolve_effective_workspace_backend(false, true) ==
        WorkspaceBackend::PureWinomeSoftware);
  CHECK(winome::ws::resolve_effective_workspace_backend(true, false) ==
        WorkspaceBackend::PureWinomeSoftware);
  CHECK(winome::ws::resolve_effective_workspace_backend(true, true) ==
        WorkspaceBackend::NativeCom);
  {
    const std::vector<std::pair<uintptr_t, uint32_t>> entries = {
        {0x001204A8ull, 4321u},
        {0x0000ABCDull, 9876u},
        {0ull, 111u},
    };
    const std::string raw =
        winome::ws::serialize_software_hidden_recovery(entries) + "badline\n0 99\n";
    const auto parsed = winome::ws::parse_software_hidden_recovery(raw);
    CHECK(parsed.size() == 2);
    CHECK(parsed[0].first == 0x001204A8ull && parsed[0].second == 4321u);
    CHECK(parsed[1].first == 0x0000ABCDull && parsed[1].second == 9876u);
  }
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Independent, 1, true, false) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 1, true, false) ==
        MultiMonitorWorkspaceMode::Span);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 1, true, true) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::PrimaryOnly, 1, true, true) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::PrimaryOnly, 2, true, true) ==
        MultiMonitorWorkspaceMode::PrimaryOnly);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 2, true, true) ==
        MultiMonitorWorkspaceMode::Span);

  // Slideshow inactive desktop must ignore stale per-desktop Wallpaper strings.
  {
    winome::WallpaperProbeInputs ss{};
    ss.background_type = 2;
    ss.slideshow_active = true;
    ss.is_active_desktop = false;
    ss.per_desktop_path = L"C:\\stale\\fixed_old.jpg";
    ss.per_desktop_exists = true;
    ss.active_per_desktop_path = L"";
    ss.any_distinct_per_desktop = true;
    ss.slideshow_current_path = L"C:\\slides\\live_slide.jpg";
    ss.slideshow_current_exists = true;
    ss.slideshow_current_mtime = 200000000ULL;
    const auto rw = winome::select_wallpaper_from_probe(ss);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == L"C:\\slides\\live_slide.jpg");
    CHECK(!rw.per_desktop);

    // When COM monitor_path exists in Slideshow mode, BOTH active and inactive
    // desktops must pick monitor_path consistently (no monitor_path <->
    // TranscodedWallpaper jump when switching workspaces).
    ss.monitor_path = L"C:\\slides\\photo_cur.jpg";
    ss.monitor_path_exists = true;
    ss.monitor_mtime = 100000000ULL;
    ss.spi_path = ss.monitor_path;
    ss.spi_path_exists = true;
    ss.transcoded_path = L"C:\\AppData\\TranscodedWallpaper";
    ss.transcoded_exists = true;
    ss.transcoded_mtime = 900000000ULL;
    ss.is_active_desktop = true;
    const auto rw_act = winome::select_wallpaper_from_probe(ss);
    ss.is_active_desktop = false;
    const auto rw_inact = winome::select_wallpaper_from_probe(ss);
    CHECK(rw_act.path == L"C:\\slides\\photo_cur.jpg");
    CHECK(rw_inact.path == L"C:\\slides\\photo_cur.jpg");
  }

  // IndependentWorkspaceModel: sticky windows must not hold open a phantom
  // workspace and push min-2 dynamic workspaces to 3.
  {
    winome::ws::IndependentWorkspaceModel m;
    m.ensure_monitor(100);
    m.reconcile({
        {1, 100, false},  // real window on WS 0
        {2, 100, true},   // window on WS 1
    });
    m.mark_sticky(2);
    m.sync_dynamic(100);
    CHECK(m.state_for(100).count == 2);
    CHECK(m.state_for(100).active == 0);
  }

  // P1/P2 IPC config.set validation for follow_windows_accent & shell_theme_mode.
  winome::IpcCallbacks empty_cbs;
  const std::string r_acc = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"config.set\",\"name\":\"follow_windows_accent\",\"value\":\"true\"}",
      empty_cbs);
  CHECK(r_acc.find("\"ok\":true") != std::string::npos);
  CHECK(winome::get_config().follow_windows_accent == true);
  const std::string r_mode = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"config.set\",\"name\":\"shell_theme_mode\",\"value\":\"light\"}",
      empty_cbs);
  CHECK(r_mode.find("\"ok\":true") != std::string::npos);
  CHECK(winome::get_config().shell_theme_mode == "light");
  const std::string r_bad = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"config.set\",\"name\":\"shell_theme_mode\",\"value\":\"neon\"}",
      empty_cbs);
  CHECK(r_bad.find("\"ok\":false") != std::string::npos);
  // Restore defaults for subsequent tests.
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"config.set\",\"name\":\"follow_windows_accent\",\"value\":\"false\"}",
            empty_cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"config.set\",\"name\":\"shell_theme_mode\",\"value\":\"dark\"}",
            empty_cbs)
            .find("\"ok\":true") != std::string::npos);
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  ScopedTempConfigDir temp_dir;
  test_config_roundtrip();
  test_config_sanitization_and_unknown_keys();
  test_config_persistence_and_i18n(&temp_dir);
  test_wifi_ssid_decoding();
  test_overview_layout_geometry();
  test_wifi_profile_xml();
  test_notification_age_formatting();
  test_systray_filtering_and_fallback();
  test_config_listener_updates();
  test_monitor_manager_geometry();
  test_virtual_desktop_profiles();
  test_app_index_and_lru_cache();
  test_app_grid_pagination();
  test_app_grid_independent_layout_and_dnd();
  test_app_grid_and_running_window_matching();
  test_dash_favorites_and_thumbs_summary();
  test_st_engine_theme_metrics();
  test_perf_metrics_and_isolated_fontmap();
  test_hot_corner_hit_test();
  test_end_session_formatting();
  test_window_theming_hwnd_filter();
  test_ipc_dispatch_and_named_pipe_roundtrip();
  test_vd_vtable_profiles_and_cache_trim();
  test_crash_recovery_snapshot_and_state();
  test_debug_runtime_ipc_sddl_and_ctl();
  test_run_dialog_helpers();
  test_plugin_host_and_real_child_process();
  test_vd_async_and_breaker_recovery();
  test_start_menu_pinned_layout_and_folder_sync();
  test_systray_v4_and_uia_candidates();
  test_overview_window_blacklist();
  test_winrt_safe_com_getter_and_notifications();
  test_win_hotkey_passthrough_classification();
  test_popover_occupies_top_band();
  test_p1_p2_theming_accent_and_vd_abi();

  // Quick Settings secondary-monitor workspace mode visibility & cycling.
  CHECK(!winome::ws::should_show_quick_settings_ws_mode_toggle(0));
  CHECK(!winome::ws::should_show_quick_settings_ws_mode_toggle(1));
  CHECK(winome::ws::should_show_quick_settings_ws_mode_toggle(2));
  CHECK(winome::ws::should_show_quick_settings_ws_mode_toggle(3));
  CHECK(winome::ws::next_multi_monitor_workspace_mode("independent") ==
        "primary_only");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("primary_only") ==
        "span");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("span") ==
        "independent");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("") == "independent");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("unknown") ==
        "independent");

  // Native taskbar ABM_SETSTATE guard (avoids Explorer's duplicate-AppBar popup)
  // and edge owner classification (distinguishes stale Explorer
  // Shell_SecondaryTrayWnd slots from third-party auto-hide AppBars).
  CHECK(winome::should_send_taskbar_autohide_state(true, false, false));
  CHECK(!winome::should_send_taskbar_autohide_state(false, false, false));
  CHECK(!winome::should_send_taskbar_autohide_state(true, true, false));
  CHECK(!winome::should_send_taskbar_autohide_state(true, false, true));
  CHECK(!winome::should_send_taskbar_autohide_state(true, false, false, false, false));
  CHECK(!winome::should_send_taskbar_autohide_state(true, false, false, true, true));

  CHECK(winome::classify_autohide_edge_owner(false, false, false) ==
        winome::AutoHideEdgeOwnerKind::None);
  CHECK(winome::classify_autohide_edge_owner(true, true, false) ==
        winome::AutoHideEdgeOwnerKind::PrimaryTaskbar);
  CHECK(winome::classify_autohide_edge_owner(true, false, true) ==
        winome::AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar);
  CHECK(winome::classify_autohide_edge_owner(true, false, false) ==
        winome::AutoHideEdgeOwnerKind::ThirdPartyAppBar);
  CHECK(winome::should_clear_stale_secondary_autohide_bar(
      false, winome::AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar));
  CHECK(!winome::should_clear_stale_secondary_autohide_bar(
      true, winome::AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar));
  CHECK(!winome::should_clear_stale_secondary_autohide_bar(
      false, winome::AutoHideEdgeOwnerKind::ThirdPartyAppBar));
  CHECK(!winome::should_clear_stale_secondary_autohide_bar(
      false, winome::AutoHideEdgeOwnerKind::PrimaryTaskbar));

  // Overlay style hardening preserves non-frame bits and clears min/max/thickframe.
  const LONG_PTR stripped = winome::strip_overlay_minimize_styles(
      static_cast<LONG_PTR>(WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS |
                            WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME));
  CHECK((stripped & WS_MINIMIZEBOX) == 0);
  CHECK((stripped & WS_MAXIMIZEBOX) == 0);
  CHECK((stripped & WS_THICKFRAME) == 0);
  CHECK((stripped & WS_POPUP) != 0);
  CHECK((stripped & WS_VISIBLE) != 0);
  CHECK((stripped & WS_CLIPSIBLINGS) != 0);

  // Launched app placement on secondary monitor centers & clamps to target work area.
  const RECT sec_work{-150, 1112, 2190, 2160};
  const RECT centered = winome::compute_launched_window_rect(
      RECT{100, 100, 900, 700}, sec_work);
  CHECK(centered.right - centered.left == 800);
  CHECK(centered.bottom - centered.top == 600);
  CHECK(centered.left == 620);
  CHECK(centered.top == 1336);
  const RECT clamped = winome::compute_launched_window_rect(
      RECT{0, 0, 3000, 2000}, sec_work);
  CHECK(clamped.left == -150);
  CHECK(clamped.top == 1112);
  CHECK(clamped.right == 2190);
  CHECK(clamped.bottom == 2160);
  const RECT def_sz = winome::compute_launched_window_rect(RECT{0, 0, 0, 0}, sec_work);
  CHECK(def_sz.right - def_sz.left == (2340 * 3) / 4);
  CHECK(def_sz.bottom - def_sz.top == (1048 * 3) / 4);
  test_workarea_clamp_guard_and_fullscreen_hysteresis();
  test_hook_watchdog_and_lockfree_ring();
  test_overview_search_helpers();
  test_live_wallpaper_helpers();
  test_panel_overview_and_workspace_dots();
  test_wpn_notifications_and_wifi_bt_sorting();
  test_power_modes_overlay_and_legacy();
  test_notification_activation_xml_and_theme_modes();
  test_multi_monitor_interaction_helpers();
  test_overlay_wndproc_chaining_no_recursion();
  test_independent_per_monitor_workspace_engine();
  test_diagnostics_zip_export();

  // Developer-mode test.* CLI translation, step expansion, single & aggregated execution.
  {
    std::string req, err;
    CHECK(winome::ctl::ctl_build_request_json(
        {"test", "trigger", "win_tap_os", "--wait", "380", "--tag", "perf,ov"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"test.trigger\"") != std::string::npos);
    CHECK(req.find("\"action\":\"win_tap_os\"") != std::string::npos);
    CHECK(req.find("\"wait_ms\":380") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"test", "run", "--preset", "slow-double-win", "--gap", "360",
         "--settle", "500", "--repeat", "3"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"test.run\"") != std::string::npos);
    CHECK(req.find("\"preset\":\"slow-double-win\"") != std::string::npos);
    CHECK(req.find("\"gap_ms\":360") != std::string::npos);
    CHECK(req.find("\"repeat\":3") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json({"test", "begin"}, &req, &err));
    CHECK(req.find("\"cmd\":\"test.begin\"") != std::string::npos);
    CHECK(winome::ctl::ctl_build_request_json({"test", "end"}, &req, &err));
    CHECK(req.find("\"cmd\":\"test.end\"") != std::string::npos);

    std::vector<std::string> expanded;
    CHECK(winome::ipc_expand_dev_test_steps("", "slow-double-win", 380,
                                            &expanded, &err));
    CHECK(expanded.size() == 3);
    CHECK(expanded[0] == "win_tap_os");
    CHECK(expanded[1] == "sleep:380");
    CHECK(expanded[2] == "win_tap_os");

    // Verify developer_mode gate and single/aggregate/session flows.
    const winome::WinomeConfig saved_cfg = winome::get_config();
    winome::WinomeConfig cfg = saved_cfg;
    cfg.developer_mode = false;
    winome::update_config(cfg);

    winome::IpcCallbacks dev_cbs{};
    dev_cbs.dev_test_action = +[](const std::string& act, std::string*) -> bool {
      if (act == "mock_anim") {
        winome::debug_append_log(
            "perf",
            "[perf] overview anim frames=15 dropped=1 avg=16.40ms "
            "p95=17.20ms max=21.10ms tick_max=1.20ms dwm_max=0.80ms panel_draws=1");
        return true;
      }
      return act == "mock_noop";
    };
    const std::string denied = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0}",
        dev_cbs);
    CHECK(denied.find("developer_mode_required") != std::string::npos);

    cfg.developer_mode = true;
    winome::update_config(cfg);

    const std::string single = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0,\"tag\":\"perf\"}",
        dev_cbs);
    CHECK(single.find("\"ok\":true") != std::string::npos);
    CHECK(single.find("\"mode\":\"single\"") != std::string::npos);
    CHECK(single.find("\"anim_runs\":1") != std::string::npos);
    CHECK(single.find("\"total_frames\":15") != std::string::npos);
    CHECK(single.find("\"total_dropped\":1") != std::string::npos);

    const std::string agg = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.run\",\"steps\":\"mock_anim,sleep:5,mock_anim\","
        "\"settle_ms\":0,\"repeat\":2,\"tag\":\"perf\"}",
        dev_cbs);
    CHECK(agg.find("\"ok\":true") != std::string::npos);
    CHECK(agg.find("\"mode\":\"aggregate\"") != std::string::npos);
    CHECK(agg.find("\"anim_runs\":4") != std::string::npos);
    CHECK(agg.find("\"total_frames\":60") != std::string::npos);
    CHECK(agg.find("\"total_dropped\":4") != std::string::npos);

    const std::string s_beg = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.begin\",\"tag\":\"perf\"}", dev_cbs);
    CHECK(s_beg.find("\"ok\":true") != std::string::npos);
    (void)winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0}",
        dev_cbs);
    (void)winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0}",
        dev_cbs);
    const std::string s_end = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.end\"}", dev_cbs);
    CHECK(s_end.find("\"ok\":true") != std::string::npos);
    CHECK(s_end.find("\"mode\":\"session\"") != std::string::npos);
    CHECK(s_end.find("\"anim_runs\":2") != std::string::npos);
    CHECK(s_end.find("\"total_frames\":30") != std::string::npos);

    winome::update_config(saved_cfg);
  }

  // Universal Developer Debug Operation Channel (dev.help / dev.op / dev.batch)
  {
    CHECK(winome::dev_resolve_vk("LWin") == VK_LWIN);
    CHECK(winome::dev_resolve_vk("Esc") == VK_ESCAPE);
    CHECK(winome::dev_resolve_vk("F2") == VK_F2);
    CHECK(winome::dev_resolve_vk("a") == 'A');
    CHECK(winome::dev_resolve_vk("0x5B") == VK_LWIN);
    CHECK(winome::dev_resolve_vk("nonexistent_key_xyz") == 0);

    winome::DevOpRequest parsed;
    std::string perr;
    CHECK(winome::dev_parse_op_shorthand("key.combo Win+Tab hold_ms=35", &parsed, &perr));
    CHECK(parsed.op == "key.combo");
    CHECK(parsed.args["keys"] == "Win+Tab");
    CHECK(parsed.args["hold_ms"] == "35");

    std::vector<winome::DevOpRequest> batch;
    CHECK(winome::dev_parse_batch_shorthand(
        "shell.overview open; sleep 10; perf.snapshot", &batch, &perr));
    CHECK(batch.size() == 3);
    CHECK(batch[0].op == "shell.overview");
    CHECK(batch[0].args["action"] == "open");
    CHECK(batch[1].op == "sleep");
    CHECK(batch[1].args["ms"] == "10");
    CHECK(batch[2].op == "perf.snapshot");

    // Newline/CRLF-delimited shorthand with UTF-8 BOM, blank lines, '#' comments,
    // and quoted '#'/'\n' values.
    CHECK(winome::dev_parse_batch_shorthand(
        "\xEF\xBB\xBF# batch comment\r\n"
        "shell.overview open\r\n"
        "\n"
        "  # indented comment\n"
        "sleep 5; gtk.css css=\"label { color: #fff; }\"\n",
        &batch, &perr));
    CHECK(batch.size() == 3);
    CHECK(batch[0].op == "shell.overview");
    CHECK(batch[1].op == "sleep");
    CHECK(batch[2].op == "gtk.css");
    CHECK(batch[2].args["css"] == "label { color: #fff; }");

    // Payload detection & multi-line JSON compaction for stdin / --file.
    CHECK(winome::ctl::ctl_batch_payload_is_json("\xEF\xBB\xBF \n  [{\"op\":\"sleep\"}]"));
    CHECK(!winome::ctl::ctl_batch_payload_is_json("sleep 10\nperf.snapshot"));
    const std::string compacted = winome::ctl::ctl_compact_json_newlines(
        "\xEF\xBB\xBF[\n  {\"op\": \"sleep\",\r\n   \"args\": {\"ms\": 5}}\n]");
    CHECK(compacted.find('\n') == std::string::npos);
    CHECK(compacted.find('\r') == std::string::npos);
    CHECK(compacted.front() == '[' && compacted.back() == ']');

    // CLI translation for winome-ctl dev help / op / batch
    std::string req, err;
    CHECK(winome::ctl::ctl_build_request_json({"dev", "help"}, &req, &err));
    CHECK(req.find("\"cmd\":\"dev.help\"") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"dev", "op", "mouse.move", "x=10", "y=20", "--wait", "50", "--logs", "--tag", "perf"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"dev.op\"") != std::string::npos);
    CHECK(req.find("\"op\":\"mouse.move\"") != std::string::npos);
    CHECK(req.find("\"x\":\"10\"") != std::string::npos);
    CHECK(req.find("\"capture_logs\":true") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"dev", "batch", "--ops", "sleep 5; perf.snapshot", "--logs", "--stop-on-error",
         "--summary-only"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"dev.batch\"") != std::string::npos);
    CHECK(req.find("\"stop_on_error\":true") != std::string::npos);
    CHECK(req.find("\"summary_only\":true") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"dev", "batch", "--json", "[\n{\"op\":\"sleep\"}\n]"}, &req, &err));
    CHECK(req.find('\n') == std::string::npos);

    // Gate check + live IPC dispatch
    const winome::WinomeConfig saved_cfg = winome::get_config();
    winome::WinomeConfig cfg = saved_cfg;
    cfg.developer_mode = false;
    winome::update_config(cfg);

    winome::IpcCallbacks dev_cbs{};
    dev_cbs.dev_shell_op = [](const std::string& op,
                              const std::map<std::string, std::string>& args,
                              std::string* out_json,
                              std::string* out_err) -> bool {
      if (op == "shell.mock") {
        auto it = args.find("v");
        *out_json = "{\"echo\":\"" + (it != args.end() ? it->second : "") + "\"}";
        return true;
      }
      *out_err = "mock_fail";
      return false;
    };
    CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"dev.help\"}", dev_cbs)
              .find("developer_mode is disabled") != std::string::npos);

    cfg.developer_mode = true;
    winome::update_config(cfg);

    CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"dev.help\"}", dev_cbs)
              .find("\"dev-universal\"") != std::string::npos);

    const std::string op_res = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.op\",\"op\":\"shell.mock\",\"args\":{\"v\":\"ok42\"},\"capture_logs\":true}",
        dev_cbs);
    CHECK(op_res.find("\"ok\":true") != std::string::npos);
    CHECK(op_res.find("\"echo\":\"ok42\"") != std::string::npos);

    const std::string snap_res = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.op\",\"op\":\"perf.snapshot\"}", dev_cbs);
    CHECK(snap_res.find("\"ok\":true") != std::string::npos);
    CHECK(snap_res.find("\"memory\":") != std::string::npos);

    const std::string batch_res = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.batch\",\"ops\":["
        "{\"op\":\"shell.mock\",\"args\":{\"v\":\"a\"}},"
        "{\"op\":\"sleep\",\"args\":{\"ms\":5}},"
        "{\"op\":\"shell.bad\"},"
        "{\"op\":\"perf.snapshot\"}],"
        "\"stop_on_error\":true,\"capture_logs\":true}",
        dev_cbs);
    CHECK(batch_res.find("\"ok\":false") != std::string::npos);
    CHECK(batch_res.find("\"executed\":3") != std::string::npos);
    CHECK(batch_res.find("\"total\":4") != std::string::npos);
    CHECK(batch_res.find("\"failed\":1") != std::string::npos);

    // summary_only omits succeeded steps while retaining failed step details.
    const std::string summary_ok = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.batch\",\"ops\":\"shell.mock v=1\\nshell.mock v=2\","
        "\"summary_only\":true}",
        dev_cbs);
    CHECK(summary_ok.find("\"ok\":true") != std::string::npos);
    CHECK(summary_ok.find("\"executed\":2") != std::string::npos);
    CHECK(summary_ok.find("\"failed\":0") != std::string::npos);
    CHECK(summary_ok.find("\"summary_only\":true") != std::string::npos);
    CHECK(summary_ok.find("\"steps\":[]") != std::string::npos);

    const std::string summary_fail = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.batch\",\"ops\":\"shell.mock v=1\\nshell.bad\\nshell.mock v=2\","
        "\"summary_only\":true}",
        dev_cbs);
    CHECK(summary_fail.find("\"ok\":false") != std::string::npos);
    CHECK(summary_fail.find("\"executed\":3") != std::string::npos);
    CHECK(summary_fail.find("\"failed\":1") != std::string::npos);
    CHECK(summary_fail.find("\"index\":1") != std::string::npos);
    CHECK(summary_fail.find("\"op\":\"shell.bad\"") != std::string::npos);
    CHECK(summary_fail.find("\"op\":\"shell.mock\"") == std::string::npos);

    winome::update_config(saved_cfg);
  }

  // Test sanitize_gdk_gl_backing_windows detaches owner, drops topmost,
  // re-cloaks, and enforces click-through/non-activatable styles on GdkWin32GL.
  {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc_owner{};
    wc_owner.cbSize = sizeof(wc_owner);
    wc_owner.lpfnWndProc = DefWindowProcW;
    wc_owner.hInstance = hinst;
    wc_owner.lpszClassName = L"WinomeSanitizeOwnerTest";
    const ATOM owner_atom = RegisterClassExW(&wc_owner);

    WNDCLASSEXW wc_gl{};
    wc_gl.cbSize = sizeof(wc_gl);
    wc_gl.lpfnWndProc = DefWindowProcW;
    wc_gl.hInstance = hinst;
    wc_gl.lpszClassName = L"GdkWin32GL";
    const ATOM gl_atom = RegisterClassExW(&wc_gl);

    HWND owner = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"WinomeSanitizeOwnerTest", L"Owner",
        WS_POPUP, 0, 0, 120, 120, nullptr, nullptr, hinst, nullptr);
    HWND gl = CreateWindowExW(
        0, L"GdkWin32GL", L"", WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0, 120, 120, owner, nullptr, hinst, nullptr);
    CHECK(owner != nullptr);
    CHECK(gl != nullptr);
    if (owner != nullptr && gl != nullptr) {
      BOOL cloak_true = TRUE;
      BOOL cloak_false = FALSE;
      DwmSetWindowAttribute(gl, DWMWA_CLOAK, &cloak_true, sizeof(cloak_true));
      ShowWindow(gl, SW_SHOWNOACTIVATE);
      // Simulate Overview cloaking owner, showing, uncloaking owner, and
      // promoting owner to topmost (which uncloaks/promotes owned popup).
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_true, sizeof(cloak_true));
      ShowWindow(owner, SW_SHOWNOACTIVATE);
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_false, sizeof(cloak_false));
      SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

      winome::sanitize_gdk_gl_backing_windows();

      CHECK(GetWindowLongPtrW(gl, GWLP_HWNDPARENT) == 0);
      const LONG_PTR ex = GetWindowLongPtrW(gl, GWL_EXSTYLE);
      CHECK((ex & WS_EX_TOPMOST) == 0);
      CHECK((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) ==
            (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT));
      DWORD cloaked_after = 0;
      DwmGetWindowAttribute(gl, DWMWA_CLOAKED, &cloaked_after,
                            sizeof(cloaked_after));
      CHECK(cloaked_after != 0);

      // Subsequent owner cloak->uncloak must no longer touch detached GL HWND.
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_true, sizeof(cloak_true));
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_false, sizeof(cloak_false));
      DWORD cloaked_persist = 0;
      DwmGetWindowAttribute(gl, DWMWA_CLOAKED, &cloaked_persist,
                            sizeof(cloaked_persist));
      CHECK(cloaked_persist != 0);
    }
    if (gl != nullptr)
      DestroyWindow(gl);
    if (owner != nullptr)
      DestroyWindow(owner);
    if (gl_atom != 0)
      UnregisterClassW(L"GdkWin32GL", hinst);
    if (owner_atom != 0)
      UnregisterClassW(L"WinomeSanitizeOwnerTest", hinst);
  }

  // Test compute_panel_band_clamp blocks GDK panel position/height drifts
  // such as (0,52 1920x32) and (0,0 1920x41) while allowing valid placements.
  {
    const RECT primary_mon{0, 0, 1920, 1080};
    RECT want{};
    CHECK(!winome::compute_panel_band_clamp(
        RECT{0, 0, 1920, 32}, primary_mon, 32, true, false, &want));
    CHECK(winome::compute_panel_band_clamp(
        RECT{0, 52, 1920, 84}, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);
    CHECK(winome::compute_panel_band_clamp(
        RECT{0, 0, 1920, 41}, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);
    CHECK(winome::compute_panel_band_clamp(
        RECT{0, 0, 0, 0}, primary_mon, 32, false, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);
    // Secondary monitor top-bar move permitted when caller verified it matches.
    CHECK(!winome::compute_panel_band_clamp(
        RECT{1920, 0, 3840, 32}, primary_mon, 32, true, true, &want));

    // Pure Z-order SetWindowPos (SWP_NOMOVE | SWP_NOSIZE) must resolve to the
    // existing panel rect and avoid spurious move/resize clamps when un-drifted.
    RECT eff{};
    CHECK(winome::resolve_panel_windowpos_rect(
        RECT{0, 0, 1920, 32}, true, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE, &eff));
    CHECK(eff.left == 0 && eff.top == 0 && eff.right == 1920 && eff.bottom == 32);
    CHECK(!winome::compute_panel_band_clamp(
        eff, primary_mon, 32, true, false, &want));

    // Real drift on SWP_NOMOVE | SWP_NOSIZE still triggers clamp repair.
    CHECK(winome::resolve_panel_windowpos_rect(
        RECT{0, 52, 1920, 84}, true, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE, &eff));
    CHECK(eff.left == 0 && eff.top == 52 && eff.right == 1920 && eff.bottom == 84);
    CHECK(winome::compute_panel_band_clamp(
        eff, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);

    // SWP_NOMOVE with a bad size clamps to 32px.
    CHECK(winome::resolve_panel_windowpos_rect(
        RECT{0, 0, 1920, 32}, true, 0, 0, 1920, 41, SWP_NOMOVE, &eff));
    CHECK(eff.left == 0 && eff.top == 0 && eff.right == 1920 && eff.bottom == 41);
    CHECK(winome::compute_panel_band_clamp(
        eff, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);

    // Missing current rect fails cleanly.
    CHECK(!winome::resolve_panel_windowpos_rect(
        RECT{}, false, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE, &eff));

    // System Z-order overlay class filter skips OS higher-band chrome, not apps.
    CHECK(winome::is_system_zorder_overlay_class(L"Shell_TrayWnd"));
    CHECK(winome::is_system_zorder_overlay_class(L"IME"));
    CHECK(winome::is_system_zorder_overlay_class(L"MSCTFIME UI"));
    CHECK(winome::is_system_zorder_overlay_class(L"tooltips_class32"));
    CHECK(winome::is_system_zorder_overlay_class(L"Windows.UI.Core.CoreWindow"));
    CHECK(winome::is_system_zorder_overlay_class(L"XamlExplorerHostIslandWindow"));
    CHECK(!winome::is_system_zorder_overlay_class(L"Chrome_WidgetWin_1"));
    CHECK(!winome::is_system_zorder_overlay_class(L"CabinetWClass"));
    CHECK(!winome::is_system_zorder_overlay_class(nullptr));
    CHECK(!winome::is_system_zorder_overlay_class(L""));
  }

  // Test compute_overview_hwnd_rect keeps Overview strictly below the top bar
  // so Overview and Panel HWNDs never overlap.
  {
    const RECT primary_mon{0, 0, 1920, 1080};
    const RECT ov_primary = winome::compute_overview_hwnd_rect(primary_mon, 32);
    CHECK(ov_primary.left == 0 && ov_primary.top == 32 &&
          ov_primary.right == 1920 && ov_primary.bottom == 1080);
    const RECT panel_primary{0, 0, 1920, 32};
    RECT inter{};
    CHECK(!IntersectRect(&inter, &ov_primary, &panel_primary));

    const RECT sec_mon{1920, 0, 3840, 1080};
    const RECT ov_sec = winome::compute_overview_hwnd_rect(sec_mon, 32);
    CHECK(ov_sec.left == 1920 && ov_sec.top == 32 &&
          ov_sec.right == 3840 && ov_sec.bottom == 1080);

    const RECT ov_nopanel = winome::compute_overview_hwnd_rect(primary_mon, 0);
    CHECK(ov_nopanel.left == 0 && ov_nopanel.top == 0 &&
          ov_nopanel.right == 1920 && ov_nopanel.bottom == 1080);

    const RECT ov_neg = winome::compute_overview_hwnd_rect(primary_mon, -10);
    CHECK(ov_neg.top == 0 && ov_neg.bottom == 1080);

    const RECT ov_huge = winome::compute_overview_hwnd_rect(primary_mon, 5000);
    CHECK(ov_huge.top == 1079 && ov_huge.bottom == 1080);
  }

  // Test IPC pipe error classification, status PID/watchdog fields,
  // inspect.panel callback wiring, and upgraded dev-channel grammar/help.
  {
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(2UL, false, false)) ==
          "not_running");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(3UL, false, false)) ==
          "not_running");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(5UL, false, false)) ==
          "ipc_access_denied");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(1314UL, false, false)) ==
          "ipc_access_denied");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(231UL, false, true)) ==
          "ipc_pipe_busy_timeout");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(0UL, true, false)) ==
          "ipc_reply_timeout");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(109UL, false, false)) ==
          "ipc_error");

    winome::IpcCallbacks cbs{};
    cbs.watchdog_pid = []() -> DWORD { return 9876UL; };
    cbs.inspect_panel_json = []() -> std::string {
      return "{\"panel_count\":1,\"open_popover_count\":0}";
    };
    const std::string st_json =
        winome::ipc_dispatch_request_json("{\"cmd\":\"status\"}", cbs);
    CHECK(st_json.find("\"ok\":true") != std::string::npos);
    CHECK(st_json.find("\"pid\":") != std::string::npos);
    CHECK(st_json.find("\"watchdog_pid\":9876") != std::string::npos);

    const std::string ip_json =
        winome::ipc_dispatch_request_json("{\"cmd\":\"inspect.panel\"}", cbs);
    CHECK(ip_json.find("\"panel_count\":1") != std::string::npos);

    const std::string help_json = winome::dev_channel_help_json();
    CHECK(help_json.find("gtk.node_at") != std::string::npos);
    CHECK(help_json.find("gtk.redraw") != std::string::npos);
    CHECK(help_json.find("fallback=mouse") != std::string::npos);
    CHECK(help_json.find("action=replace|append|list|clear") != std::string::npos);
    CHECK(help_json.find("(read-only)") != std::string::npos);
    CHECK(help_json.find("auto when screen=true") != std::string::npos);

    winome::DevOpRequest parsed;
    std::string perr;
    CHECK(winome::dev_parse_op_shorthand("gtk.css list", &parsed, &perr));
    CHECK(parsed.op == "gtk.css" && parsed.args["action"] == "list");
    CHECK(winome::dev_parse_op_shorthand("gtk.redraw 0x10A0", &parsed, &perr));
    CHECK(parsed.op == "gtk.redraw" && parsed.args["window"] == "0x10A0");
    CHECK(winome::dev_parse_op_shorthand(
        "gtk.tree window=0 measure=true max_depth=4", &parsed, &perr));
    CHECK(parsed.op == "gtk.tree" && parsed.args["measure"] == "true");
    CHECK(winome::dev_parse_op_shorthand(
        "gtk.node_at x=120 y=16 screen=true", &parsed, &perr));
    CHECK(parsed.op == "gtk.node_at" && parsed.args["screen"] == "true");
  }

  // Test merge_gdk_debug_dcomp (GTK >= 4.24 DirectComposition opt-in) &
  // merge_gsk_debug_full_redraw (GTK 4.22.4 / 4.24+ DComp Present1 workaround)
  {
    CHECK(winome::merge_gdk_debug_dcomp(nullptr, nullptr) == "dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("", nullptr) == "dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("events", nullptr) == "events,dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("dcomp", nullptr) == "dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("events:dcomp", nullptr) == "events:dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("all", nullptr) == "all");
    CHECK(winome::merge_gdk_debug_dcomp("no-dcomp", nullptr) == "no-dcomp");
    CHECK(winome::merge_gdk_debug_dcomp(nullptr, "0") == "");
    CHECK(winome::merge_gdk_debug_dcomp("events", "false") == "events");

    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", "1") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("", "cairo", "1") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", "1") ==
          "profile,full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("full-redraw", "cairo", "1") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(
              "profile,full-redraw", "cairo", "1") == "profile,full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("all", "cairo", "1") == "all");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "gl", "1") == "");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", "0") == "");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", "false") ==
          "profile");
    // GTK >= 4.24 signals DComp via GDK_DEBUG=dcomp (even without legacy flag).
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", nullptr,
                                              "dcomp") == "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", "0", "dcomp") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", nullptr,
                                              "events:dcomp") ==
          "profile,full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", nullptr,
                                              "all") == "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", nullptr,
                                              "no-dcomp") == "");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", nullptr,
                                              "events") == "profile");
  }

  // Test Wi-Fi non-blocking AP snapshot cache (empty, populated copy, clear)
  {
    winome_wifi_set_cached_networks_for_test(nullptr, 0);
    WinomeWifiNetwork* out = nullptr;
    guint out_count = 99;
    CHECK(!winome_wifi_get_cached_networks(&out, &out_count));
    CHECK(out == nullptr && out_count == 0);

    WinomeWifiNetwork seed[2]{};
    std::snprintf(seed[0].ssid, sizeof(seed[0].ssid), "HomeNet");
    seed[0].signal_quality = 88;
    seed[0].connected = TRUE;
    seed[0].secured = TRUE;
    seed[0].connectable = TRUE;
    std::snprintf(seed[1].ssid, sizeof(seed[1].ssid), "CafeGuest");
    seed[1].signal_quality = 54;
    seed[1].connected = FALSE;
    seed[1].secured = FALSE;
    seed[1].connectable = TRUE;

    winome_wifi_set_cached_networks_for_test(seed, 2);
    CHECK(winome_wifi_get_cached_networks(&out, &out_count));
    CHECK(out != nullptr && out_count == 2);
    CHECK(std::strcmp(out[0].ssid, "HomeNet") == 0 && out[0].signal_quality == 88);
    CHECK(std::strcmp(out[1].ssid, "CafeGuest") == 0 && out[1].signal_quality == 54);
    winome_wifi_free_networks(out);
    out = nullptr;

    winome_wifi_set_cached_networks_for_test(nullptr, 0);
    CHECK(!winome_wifi_get_cached_networks(&out, &out_count));
    CHECK(out == nullptr && out_count == 0);
  }

  // Test workspace-switcher OSD bottom-center geometry and Overview VD rescue helpers
  {
    const RECT primary{0, 0, 1920, 1080};
    const RECT osd_1x =
        winome::compute_ws_osd_hwnd_rect(primary, 124, 68, 60.0, 8.0, 1);
    CHECK(osd_1x.right - osd_1x.left == 124);
    CHECK(osd_1x.bottom - osd_1x.top == 68);
    CHECK(osd_1x.left == (1920 - 124) / 2);
    CHECK(osd_1x.top == 1080 - 52 - 68);
    CHECK(osd_1x.left > 0 && osd_1x.top > 0);

    const RECT osd_2x =
        winome::compute_ws_osd_hwnd_rect(primary, 124, 68, 60.0, 8.0, 2);
    CHECK(osd_2x.right - osd_2x.left == 248);
    CHECK(osd_2x.bottom - osd_2x.top == 136);
    CHECK(osd_2x.left == (1920 - 248) / 2);
    CHECK(osd_2x.top == 1080 - 104 - 136);

    const RECT secondary{1920, 0, 3840, 1080};
    const RECT osd_sec =
        winome::compute_ws_osd_hwnd_rect(secondary, 124, 68, 60.0, 8.0, 1);
    CHECK(osd_sec.left == 1920 + (1920 - 124) / 2);
    CHECK(osd_sec.bottom <= secondary.bottom);

    const RECT oversized =
        winome::compute_ws_osd_hwnd_rect(primary, 3000, 1500, 60.0, 8.0, 1);
    CHECK(oversized.left == 0 && oversized.top == 0);

    CHECK(winome::resolve_native_desktop_for_overview_rescue(
              winome::ws::MultiMonitorWorkspaceMode::Independent, 3, 2) == 0);
    CHECK(winome::resolve_native_desktop_for_overview_rescue(
              winome::ws::MultiMonitorWorkspaceMode::Span, 2, 1) == 2);
    CHECK(winome::resolve_native_desktop_for_overview_rescue(
              winome::ws::MultiMonitorWorkspaceMode::PrimaryOnly, -1, 1) == 1);

    constexpr DWORD kCloakApp = 0x1u;
    constexpr DWORD kCloakShell = 0x2u;
    CHECK(winome::should_rescue_overview_vd_cloak(kCloakShell, true, true));
    CHECK(winome::should_rescue_overview_vd_cloak(
        kCloakApp | kCloakShell, true, true));
    CHECK(!winome::should_rescue_overview_vd_cloak(kCloakApp, true, true));
    CHECK(!winome::should_rescue_overview_vd_cloak(0u, true, true));
    CHECK(!winome::should_rescue_overview_vd_cloak(kCloakShell, false, true));
    CHECK(!winome::should_rescue_overview_vd_cloak(kCloakShell, true, false));

    // Alt+F2 Run Dialog exact monitor centering (primary and offset secondary).
    {
      const RECT rd_primary{0, 0, 1920, 1080};
      const RECT rd1 = winome::compute_run_dialog_centered_rect(rd_primary, 408, 200);
      CHECK(rd1.left == 756 && rd1.top == 440 && rd1.right == 1164 && rd1.bottom == 640);
      const RECT rd_secondary{-1920, 0, 0, 1080};
      const RECT rd2 = winome::compute_run_dialog_centered_rect(rd_secondary, 408, 200);
      CHECK(rd2.left == -1164 && rd2.top == 440 && rd2.right == -756 && rd2.bottom == 640);
    }

    // Calendar 6-week lead padding policy matching gnome-shell calendar.js.
    CHECK(winome::compute_calendar_grid_lead_days(0, 0) == 7);  // Nov 2026 Sun-start
    CHECK(winome::compute_calendar_grid_lead_days(0, 1) == 6);  // Nov 2026 Mon-start
    CHECK(winome::compute_calendar_grid_lead_days(1, 1) == 7);  // Feb 2010 Mon-start
    CHECK(winome::compute_calendar_grid_lead_days(6, 0) == 6);  // Dec 2012 Sun-start

    // Month-change day clamping.
    CHECK(winome::clamp_day_for_month(2026, 2, 31) == 28);
    CHECK(winome::clamp_day_for_month(2024, 2, 31) == 29);
    CHECK(winome::clamp_day_for_month(2026, 4, 31) == 30);
    CHECK(winome::clamp_day_for_month(2026, 11, 28) == 28);
  }

  // Background Apps + Tray App merge, dedupe, and localization helpers.
  {
    std::string detail;
    CHECK(winome::compact_tray_title_and_detail("Clash Verge - Tun On\nProxy", "clash-verge", &detail) == "Clash Verge");
    CHECK(detail == "Tun On Proxy");
    CHECK(winome::compact_tray_title_and_detail("Steam", "steam", &detail) == "Steam");
    CHECK(detail.empty());

    CHECK(winome::format_background_app_subtitle(
              winome::BackgroundAppKind::TrayApp, "Ready", true) ==
          "\xE6\x89\x98\xE7\x9B\x98\xE5\xBA\x94\xE7\x94\xA8 \xC2\xB7 Ready");
    CHECK(winome::format_background_app_subtitle(
              winome::BackgroundAppKind::BackgroundApp, "", true) ==
          "\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8");
    CHECK(winome::format_background_apps_toggle_title(3, false) ==
          "3 Background Apps");
    CHECK(winome::format_background_apps_toggle_title(1, false) ==
          "1 Background App");
    CHECK(winome::format_background_apps_header_subtitle(2, 1, false) ==
          "2 tray \xC2\xB7 1 background");

    CHECK(winome::is_ignored_background_exe("explorer.exe"));
    CHECK(winome::is_ignored_background_exe("winome.exe"));
    CHECK(winome::is_ignored_background_exe("msedgewebview2.exe"));
    CHECK(!winome::is_ignored_background_exe("spotify.exe"));

    std::vector<winome::TrayIconEntry> tray_items;
    winome::TrayIconEntry t1;
    t1.id = 101;
    t1.title = "Steam - Online";
    t1.app_hint = "steam";
    t1.target_hwnd = 0x1111;
    tray_items.push_back(t1);

    std::unordered_map<uint64_t, winome::TrayOwnerMeta> owners;
    owners[101] = winome::TrayOwnerMeta{2001, "steam.exe", ""};

    std::vector<winome::AppEntry> installed;
    winome::AppEntry steam;
    steam.id = "steam.exe";
    steam.name = "Steam";
    steam.name_lower = "steam";
    steam.target_lower = "steam.exe";
    installed.push_back(steam);

    winome::AppEntry spotify;
    spotify.id = "spotify.exe";
    spotify.name = "Spotify";
    spotify.name_lower = "spotify";
    spotify.target_lower = "spotify.exe";
    installed.push_back(spotify);

    winome::AppEntry code;
    code.id = "code.exe";
    code.name = "VS Code";
    code.name_lower = "vs code";
    code.target_lower = "code.exe";
    installed.push_back(code);

    std::vector<winome::RawProcessInfo> procs = {
        {1000, "winome.exe", 0, ""},       // self PID ignored
        {1001, "explorer.exe", 0, ""},     // ignored system shell
        {2001, "steam.exe", 0, ""},        // owned by tray -> deduped from BG apps
        {2002, "spotify.exe", 0, ""},      // background process 1
        {2003, "spotify.exe", 0, ""},      // background process 2 (multi-PID grouped)
        {2004, "code.exe", 0, ""},         // has visible window -> excluded
    };

    std::vector<winome::RunningWindow> windows;
    winome::RunningWindow code_win;
    code_win.canonical_id = "code.exe";
    code_win.exe_norm = "code.exe";
    code_win.exe_base_lower = "code.exe";
    windows.push_back(code_win);

    // include_tray=true: Steam as TrayApp, Spotify as single grouped BackgroundApp.
    const auto merged = winome::merge_background_and_tray_apps(
        tray_items, owners, installed, procs, windows, true, 1000);
    CHECK(merged.size() == 2);
    CHECK(merged[0].kind == winome::BackgroundAppKind::TrayApp);
    CHECK(merged[0].title == "Steam");
    CHECK(merged[0].detail == "Online");
    CHECK(merged[0].app_id == "steam.exe");
    CHECK(merged[1].kind == winome::BackgroundAppKind::BackgroundApp);
    CHECK(merged[1].title == "Spotify");
    CHECK(merged[1].pids.size() == 2);

    // include_tray=false: Tray items hidden from QS, Steam still not duplicated as BG.
    const auto bg_only = winome::merge_background_and_tray_apps(
        tray_items, owners, installed, procs, windows, false, 1000);
    CHECK(bg_only.size() == 1);
    CHECK(bg_only[0].kind == winome::BackgroundAppKind::BackgroundApp);
    CHECK(bg_only[0].title == "Spotify");
  }

  // Test fullscreen-panel Overview open/uncloak synchronization helpers.
  {
    CHECK(!winome::overview_view_requires_panel_visible(false, false));
    CHECK(winome::overview_view_requires_panel_visible(false, true));
    CHECK(winome::overview_view_requires_panel_visible(true, false));
    CHECK(winome::overview_view_requires_panel_visible(true, true));

    // Uncloak not armed: never complete regardless of paint/timer flags.
    CHECK(!winome::should_complete_overview_uncloak(false, false, false, false));
    CHECK(!winome::should_complete_overview_uncloak(false, true, false, false));
    CHECK(!winome::should_complete_overview_uncloak(false, true, false, true));

    // Armed: wait until BOTH Overview painted and panel finished unhide paint.
    CHECK(!winome::should_complete_overview_uncloak(true, false, false, false));
    CHECK(!winome::should_complete_overview_uncloak(true, true, true, false));
    CHECK(!winome::should_complete_overview_uncloak(true, false, true, false));
    CHECK(winome::should_complete_overview_uncloak(true, true, false, false));

    // Fallback timer overrides incomplete paints when armed.
    CHECK(winome::should_complete_overview_uncloak(true, false, true, true));
    CHECK(winome::should_complete_overview_uncloak(true, true, true, true));
  }

  // Test Show Desktop (Win+D / Win+M) class classification & immediate unhide gate.
  {
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"Progman"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"WorkerW"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"SHELLDLL_DefView"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"SysListView32"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"Shell_TrayWnd"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"Shell_SecondaryTrayWnd"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"IME"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"MSCTFIME UI"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"tooltips_class32"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"ForegroundStaging"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"Chrome_WidgetWin_1"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(nullptr));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L""));

    winome::FullscreenHysteresisTracker sd_tracker;
    HMONITOR sd_mon = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x9ABC));
    winome::FullscreenEvalInput sd_in{};
    sd_in.now_ms = 1000;
    sd_in.currently_hidden = true;
    sd_in.tracked_fs_mon = sd_mon;
    sd_in.fg_is_transient_or_null = true;
    sd_in.tracked_fs_still_covering = true;
    sd_in.immediate_unhide = true;
    auto sd_res = sd_tracker.step(sd_in);
    CHECK(sd_res.effective_fullscreen_mon == nullptr);
    CHECK(sd_res.cancel_unhide_timer);
    CHECK(!sd_res.schedule_unhide_timer);

    // Locked session and active raw fullscreen still keep the panel hidden.
    sd_in.session_locked = true;
    CHECK(sd_tracker.step(sd_in).hide_all_locked);
    sd_in.session_locked = false;
    sd_in.raw_fullscreen_mon = sd_mon;
    CHECK(sd_tracker.step(sd_in).effective_fullscreen_mon == sd_mon);
  }

  // Test WorkareaAssertGuard stability window across quick 220ms trailing checks
  // and full exponential backoff escalation (1s -> 2s -> 4s -> 8s).
  {
    const RECT want{0, 32, 1920, 1080};
    const RECT reset{0, 0, 1920, 1080};
    winome::WorkareaAssertGuard storm;
    int64_t t = 10000;
    for (int k = 0; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
      CHECK(storm.evaluate(t, want, reset, true, false, false) ==
            winome::WorkareaAssertAction::Apply);
      t += 150;
    }
    // Exceeding kMaxBurstApplies enters kBackoffDurationMs backoff (consecutive_backoff_count = 1).
    const int64_t b0 = winome::WorkareaAssertGuard::kBackoffDurationMs;
    const int64_t b1 = std::min(b0 * 2, winome::WorkareaAssertGuard::kMaxBackoffDurationMs);
    const int64_t b2 = std::min(b0 * 4, winome::WorkareaAssertGuard::kMaxBackoffDurationMs);
    const int64_t b3 = std::min(b0 * 8, winome::WorkareaAssertGuard::kMaxBackoffDurationMs);
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 1);
    CHECK(storm.backoff_until_ms == t + b0);

    // Wake after first backoff -> probe Apply.
    t += b0 + 25;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);

    // 220ms trailing check sees matching workarea before Explorer's ~480ms reset:
    // MUST NOT clear consecutive_backoff_count!
    CHECK(storm.evaluate(t + 220, want, want, true, false, false) ==
          winome::WorkareaAssertAction::SkipUnchanged);
    CHECK(storm.consecutive_backoff_count == 1);

    // Explorer overwrites at 486ms -> escalates to 2x, 4x, 8x (capped at kMaxBackoffDurationMs).
    t += 486;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 2);
    CHECK(storm.backoff_until_ms == t + b1);

    t += b1 + 25;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
    t += 486;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 3);
    CHECK(storm.backoff_until_ms == t + b2);

    t += b2 + 25;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
    t += 486;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 4);
    CHECK(storm.backoff_until_ms == t + b3);

    // Only once backoff expires AND workarea stays matching >= kStableResetMs
    // does escalation reset cleanly.
    t += b3 + winome::WorkareaAssertGuard::kStableResetMs;
    CHECK(storm.evaluate(t, want, want, true, false, false) ==
          winome::WorkareaAssertAction::SkipUnchanged);
    CHECK(storm.consecutive_backoff_count == 0);
  }

  // Test TaskbarRehideTracker rapid re-show detection & DWM cloak fallback.
  {
    winome::TaskbarRehideTracker rt;
    // Spaced re-shows (>10s apart) always apply normal SW_HIDE.
    CHECK(rt.on_visible_detected(1000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(12000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(!rt.cloak_fallback);

    // 3 rapid re-shows within 10s return ApplyHide; 4th triggers CloakOnly.
    CHECK(rt.on_visible_detected(13500) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(15000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(!rt.cloak_fallback);
    CHECK(rt.on_visible_detected(16500) == winome::TaskbarRehideAction::CloakOnly);
    CHECK(rt.cloak_fallback);
    CHECK(rt.on_visible_detected(30000) == winome::TaskbarRehideAction::CloakOnly);

    // After kCloakFallbackExpiryMs (30s) without reset, tracker auto-recovers
    // back to ApplyHide so taskbar suppression is never permanently disabled.
    CHECK(rt.on_visible_detected(46600) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(!rt.cloak_fallback);

    // Same-burst child show events (<400ms apart, e.g. wallpaper/theme update
    // firing 10 Shell_TrayWnd + XAML child EVENT_OBJECT_SHOW notifications in
    // 50ms) are deduplicated and must NEVER trip CloakOnly.
    rt.reset();
    for (uint64_t t = 50000; t < 50100; t += 10) {
      CHECK(rt.on_visible_detected(t) == winome::TaskbarRehideAction::ApplyHide);
      CHECK(!rt.cloak_fallback);
    }

    rt.reset();
    CHECK(!rt.cloak_fallback);
    CHECK(rt.on_visible_detected(31000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.in_workarea_settle_cooldown(31100));
    CHECK(!rt.in_workarea_settle_cooldown(31400));

    // Uncloak during CloakOnly keeps CloakOnly and enters autohide cooldown.
    CHECK(rt.on_visible_detected(32000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(33000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(34000) == winome::TaskbarRehideAction::CloakOnly);
    CHECK(!rt.should_assert_autohide(34500));
    CHECK(rt.on_uncloaked_detected(36000) == winome::TaskbarRehideAction::CloakOnly);
    CHECK(rt.in_workarea_settle_cooldown(36150));
    CHECK(!rt.should_assert_autohide(36150));
    CHECK(rt.should_assert_autohide(41000));
  }

  // Test compute_desired_workarea_rect edge preservation during Explorer contention.
  {
    const RECT full_mon{0, 0, 1920, 1080};
    const RECT explorer_wa{0, 0, 1920, 1032};
    const RECT full_claim =
        winome::compute_desired_workarea_rect(full_mon, explorer_wa, 32, false);
    CHECK(full_claim.left == 0 && full_claim.top == 32 &&
          full_claim.right == 1920 && full_claim.bottom == 1080);

    const RECT preserved =
        winome::compute_desired_workarea_rect(full_mon, explorer_wa, 32, true);
    CHECK(preserved.left == 0 && preserved.top == 32 &&
          preserved.right == 1920 && preserved.bottom == 1032);
  }

  // Test wallpaper-resolver pure logic: GUID formatting, desktop color parsing,
  // per-desktop isolation, slideshow/spotlight mtime precedence, and solid color.
  {
    const GUID zero_g{};
    CHECK(!winome::is_non_null_guid(zero_g));
    const GUID g{0x12345678, 0x9abc, 0xdef0,
                 {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}};
    CHECK(winome::is_non_null_guid(g));
    CHECK(winome::format_guid_braced_upper(g) ==
          L"{12345678-9ABC-DEF0-1122-334455667788}");

    CHECK(winome::parse_desktop_color_rgb(L"18 52 86", RGB(0, 0, 0)) ==
          0x00123456u);
    CHECK(winome::parse_desktop_color_rgb(L"bad", RGB(10, 20, 30)) ==
          0x000A141Eu);

    // Solid color (BackgroundType == 1) without live image -> SolidColor.
    winome::WallpaperProbeInputs in{};
    in.background_type = 1;
    in.is_active_desktop = true;
    in.solid_color_rgb = 0x0024486Cu;
    in.transcoded_path = L"C:\\stale\\TranscodedWallpaper";
    in.transcoded_exists = true;
    auto rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::SolidColor);
    CHECK(rw.color_rgb == 0x0024486Cu);

    // Win11 per-desktop wallpapers differ -> active uses its per-desktop path.
    in = {};
    in.background_type = 0;
    in.is_active_desktop = true;
    in.any_distinct_per_desktop = true;
    in.per_desktop_path = L"C:\\walls\\ws2.jpg";
    in.per_desktop_exists = true;
    in.monitor_path = L"C:\\walls\\ws1_stale.jpg";
    in.monitor_path_exists = true;
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.per_desktop);
    CHECK(rw.path == L"C:\\walls\\ws2.jpg");

    // Inactive desktop uses its own distinct per-desktop wallpaper.
    in.is_active_desktop = false;
    in.per_desktop_path = L"C:\\walls\\ws3.png";
    in.per_desktop_exists = true;
    in.active_per_desktop_path = L"C:\\walls\\ws2.jpg";
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.per_desktop);
    CHECK(rw.path == L"C:\\walls\\ws3.png");

    // Slideshow (BackgroundType == 2) with stale SPI_GETDESKWALLPAPER prefers
    // CurrentWallpaperPath over stale SPI when COM monitor path is unavailable.
    in = {};
    in.background_type = 2;
    in.is_active_desktop = true;
    in.spi_path = L"C:\\walls\\old_spi.jpg";
    in.spi_path_exists = true;
    in.spi_mtime = 100000000ULL;
    in.slideshow_current_path = L"C:\\walls\\slide_now.jpg";
    in.slideshow_current_exists = true;
    in.slideshow_current_mtime = 200000000ULL;
    in.transcoded_path = L"C:\\AppData\\TranscodedWallpaper";
    in.transcoded_exists = true;
    in.transcoded_mtime = 150000000ULL;
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == L"C:\\walls\\slide_now.jpg");

    // Spotlight (BackgroundType == 3) when TranscodedWallpaper is much newer
    // (>2s) than CurrentWallpaperPath picks TranscodedWallpaper.
    in.background_type = 3;
    in.transcoded_mtime = 300000000ULL;
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == L"C:\\AppData\\TranscodedWallpaper");

    // Pre-composed Explorer CachedImage_<W>_<H>_POS<pos>.jpg on single-monitor
    // matches Windows's top-biased crop exactly when fresh (within 2s of
    // TranscodedWallpaper mtime); falls back when stale or multi-monitor.
    in = {};
    in.background_type = 2;
    in.is_active_desktop = true;
    in.single_monitor = true;
    in.fit = winome::WallpaperFit::Fill;
    in.monitor_path = L"C:\\walls\\tall_photo.jpg";
    in.monitor_path_exists = true;
    in.transcoded_path = L"C:\\AppData\\TranscodedWallpaper";
    in.transcoded_exists = true;
    in.transcoded_mtime = 500000000ULL;
    in.cached_image_path = L"C:\\AppData\\CachedFiles\\CachedImage_1920_1080_POS4.jpg";
    in.cached_image_exists = true;
    in.cached_image_mtime = 500000000ULL;
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == in.cached_image_path);
    CHECK(rw.fit == winome::WallpaperFit::Fill);

    // Stale CachedImage (even slightly older than TranscodedWallpaper — e.g.
    // 500ms older right after switching from wallpaper 1 to wallpaper 2) must
    // NEVER win over fresh TranscodedWallpaper.
    in.cached_image_mtime = 495000000ULL;
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == in.transcoded_path);

    // Multi-monitor must not use single-monitor CachedImage.
    in.cached_image_mtime = 500000000ULL;
    in.single_monitor = false;
    rw = winome::select_wallpaper_from_probe(in);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == in.monitor_path);
  }

  // Test non-blocking DDC/CI probe cadence & injected IME window class filtering.
  {
    constexpr int64_t kSec = 1000LL * 1000;
    // In-flight probe always suppresses overlapping worker probes.
    CHECK(!winome::dxva2_cache_needs_probe(false, false, false, 0, true));
    CHECK(!winome::dxva2_cache_needs_probe(true, true, true, 60 * kSec, true));
    // Unprobed or monitor change triggers probe immediately.
    CHECK(winome::dxva2_cache_needs_probe(false, false, true, 0, false));
    CHECK(winome::dxva2_cache_needs_probe(true, false, false, 10 * kSec, false));
    // Unsupported desktop monitors wait 300s before re-probing.
    CHECK(!winome::dxva2_cache_needs_probe(true, false, true, 60 * kSec, false));
    CHECK(!winome::dxva2_cache_needs_probe(true, false, true, 299 * kSec, false));
    CHECK(winome::dxva2_cache_needs_probe(true, false, true, 300 * kSec, false));
    // Supported DDC/CI monitors refresh asynchronously every 5s.
    CHECK(!winome::dxva2_cache_needs_probe(true, true, true, 4 * kSec, false));
    CHECK(winome::dxva2_cache_needs_probe(true, true, true, 5 * kSec, false));

    // Only WINOME's own GTK/control classes count as WINOME shell windows.
    CHECK(winome::is_winome_shell_window_class(L"gdkSurfaceToplevel"));
    CHECK(winome::is_winome_shell_window_class(L"gdkSurfacePopup"));
    CHECK(winome::is_winome_shell_window_class(L"WINOME_ControlWindow"));
    CHECK(!winome::is_winome_shell_window_class(L"SoPY_Status"));
    CHECK(!winome::is_winome_shell_window_class(L"IME"));
    CHECK(!winome::is_winome_shell_window_class(L"MSCTFIME UI"));
    CHECK(!winome::is_winome_shell_window_class(L"tooltips_class32"));
    CHECK(!winome::is_winome_shell_window_class(L"OleMainThreadWndClass"));
    CHECK(!winome::is_winome_shell_window_class(L"Chrome_WidgetWin_1"));
    CHECK(!winome::is_winome_shell_window_class(nullptr));
    CHECK(!winome::is_winome_shell_window_class(L""));
    CHECK(winome::is_system_zorder_overlay_class(L"SoPY_Status"));
  }

  // Test order-independent OverviewWindowStamp live-refresh change detection.
  {
    const auto mk_hwnd = [](uintptr_t v) { return reinterpret_cast<HWND>(v); };
    const auto mk_mon = [](uintptr_t v) {
      return reinterpret_cast<HMONITOR>(v);
    };

    const std::vector<winome::OverviewWindowStamp> empty;
    CHECK(!winome::overview_window_stamps_changed(empty, empty));

    winome::OverviewWindowStamp s1{mk_hwnd(0x101), mk_mon(0x1), false, 0};
    winome::OverviewWindowStamp s2{mk_hwnd(0x102), mk_mon(0x1), false, 0};
    const std::vector<winome::OverviewWindowStamp> order_a{s1, s2};
    const std::vector<winome::OverviewWindowStamp> order_b{s2, s1};
    // Pure Z-order permutation does not trigger an overview rebuild.
    CHECK(!winome::overview_window_stamps_changed(order_a, order_b));

    // Newly appeared window triggers relayout.
    winome::OverviewWindowStamp s3{mk_hwnd(0x103), mk_mon(0x1), false, 0};
    const std::vector<winome::OverviewWindowStamp> added{s1, s2, s3};
    CHECK(winome::overview_window_stamps_changed(order_a, added));
    CHECK(winome::overview_window_stamps_changed(empty, added));

    // Removed/closed/hidden window triggers relayout.
    const std::vector<winome::OverviewWindowStamp> removed{s1};
    CHECK(winome::overview_window_stamps_changed(order_a, removed));

    // Cross-monitor move triggers relayout.
    winome::OverviewWindowStamp s2_mon2{mk_hwnd(0x102), mk_mon(0x2), false, 0};
    CHECK(winome::overview_window_stamps_changed(order_a, {s1, s2_mon2}));

    // Minimize/restore state toggle triggers relayout.
    winome::OverviewWindowStamp s2_min{mk_hwnd(0x102), mk_mon(0x1), true, 0};
    CHECK(winome::overview_window_stamps_changed(order_a, {s1, s2_min}));

    // Virtual-desktop cloak transition triggers relayout.
    winome::OverviewWindowStamp s2_cloak{mk_hwnd(0x102), mk_mon(0x1), false, 2};
    CHECK(winome::overview_window_stamps_changed(order_a, {s1, s2_cloak}));
  }

  // Test minimized corner origin, restored rect offset, and click-vs-drag guards.
  {
    const RECT full_ws{0, 32, 1920, 1080};
    const RECT corner = winome::compute_minimized_corner_rect(full_ws);
    CHECK(corner.left == 0 && corner.top == 32 && corner.right == 1 &&
          corner.bottom == 33);

    const RECT mon0{0, 0, 1920, 1080};
    const RECT work0{0, 32, 1920, 1080};
    const RECT norm{100, 100, 900, 700};
    const RECT restored =
        winome::compute_restored_window_rect(norm, 0, mon0, work0);
    CHECK(restored.left == 100 && restored.top == 132 &&
          restored.right == 900 && restored.bottom == 732);

    const RECT restored_max = winome::compute_restored_window_rect(
        norm, WPF_RESTORETOMAXIMIZED, mon0, work0);
    CHECK(EqualRect(&restored_max, &work0));

    // Secondary monitor keeps monitor origin aligned and only adds workarea offset.
    const RECT mon1{1920, 0, 3840, 1080};
    const RECT work1{1920, 32, 3840, 1080};
    const RECT norm1{2020, 50, 2820, 650};
    const RECT restored1 =
        winome::compute_restored_window_rect(norm1, 0, mon1, work1);
    CHECK(restored1.left == 2020 && restored1.top == 82 &&
          restored1.right == 2820 && restored1.bottom == 682);

    // Drag hysteresis ignores micro-jitter up to 11.9px, accepts >= 12px.
    CHECK(!winome::should_start_overview_slot_drag(0.0, 0.0));
    CHECK(!winome::should_start_overview_slot_drag(8.0, 8.0));
    CHECK(winome::should_start_overview_slot_drag(12.0, 0.0));
    CHECK(winome::should_start_overview_slot_drag(9.0, 9.0));

    // Post-drag click suppression only triggers inside the 30ms release window.
    CHECK(!winome::should_suppress_post_drag_click(100000, 0));
    CHECK(winome::should_suppress_post_drag_click(105000, 100000));
    CHECK(!winome::should_suppress_post_drag_click(130000, 100000));
    CHECK(!winome::should_suppress_post_drag_click(99999, 100000));
  }

  // --- Phase 0: Out-of-process worker protocol, SHM, and supervisor tests ---
  {
    // 1. Frame encode/decode (normal, multi-frame, partial, oversize error).
    std::string w1, w2;
    CHECK(winome::worker_frame_encode("{\"op\":\"ping\"}", &w1));
    CHECK(winome::worker_frame_encode("{\"ok\":true}", &w2));
    std::string stream = w1 + w2;
    std::string out1, out2;
    bool err = false;
    // Partial header/body yields 0 bytes consumed without error.
    CHECK(winome::worker_frame_decode_next(stream.data(), 3, &out1, &err) == 0);
    CHECK(!err);
    CHECK(winome::worker_frame_decode_next(stream.data(), w1.size() - 1, &out1, &err) == 0);
    CHECK(!err);
    const size_t c1 = winome::worker_frame_decode_next(stream.data(), stream.size(), &out1, &err);
    CHECK(c1 == w1.size() && !err && out1 == "{\"op\":\"ping\"}");
    const size_t c2 = winome::worker_frame_decode_next(
        stream.data() + c1, stream.size() - c1, &out2, &err);
    CHECK(c2 == w2.size() && !err && out2 == "{\"ok\":true}");

    // Oversized frame header flags error immediately.
    const uint8_t bad_hdr[4] = {0xFF, 0xFF, 0xFF, 0x7F};
    CHECK(winome::worker_frame_decode_next(
              reinterpret_cast<const char*>(bad_hdr), 4, &out1, &err) == 0);
    CHECK(err);

    // 2. Zero-dependency JSON helpers.
    const std::string sample =
        "{\"type\":\"resp\",\"id\":42,\"ok\":true,\"neg\":-7,\"rtt\":1.25,"
        "\"msg\":\"hi\\n\\\"winome\\\"\",\"data\":{\"nested\":[1,2]}}";
    std::string s_val, raw_val;
    uint64_t u_val = 0;
    int64_t i_val = 0;
    double d_val = 0.0;
    bool b_val = false;
    CHECK(winome::worker_json_get_string(sample, "type", &s_val) && s_val == "resp");
    CHECK(winome::worker_json_get_string(sample, "msg", &s_val) && s_val == "hi\n\"winome\"");
    CHECK(winome::worker_json_get_uint64(sample, "id", &u_val) && u_val == 42u);
    CHECK(winome::worker_json_get_int64(sample, "neg", &i_val) && i_val == -7);
    CHECK(winome::worker_json_get_double(sample, "rtt", &d_val) && std::fabs(d_val - 1.25) < 1e-6);
    CHECK(winome::worker_json_get_bool(sample, "ok", &b_val) && b_val);
    CHECK(winome::worker_json_get_raw(sample, "data", &raw_val) && raw_val == "{\"nested\":[1,2]}");

    // 3. Double-buffered Named Shared Memory roundtrip & unchanged-seq skip.
    const std::wstring shm_name =
        winome::worker_shm_name(GetCurrentProcessId(), "unit", "buf", 1);
    winome::WorkerShmDoubleBuffer writer;
    winome::WorkerShmDoubleBuffer reader;
    CHECK(writer.create(shm_name, 1024));
    CHECK(reader.open_read_only(shm_name));
    const std::vector<uint8_t> px1(16, 0xAB);
    uint64_t seq1 = 0;
    CHECK(writer.write(2, 2, 8, winome::WorkerPixelFormat::Rgba8,
                       px1.data(), static_cast<uint32_t>(px1.size()), 7, &seq1));
    CHECK(seq1 == 1);
    winome::WorkerShmFrame frame;
    uint64_t seen_seq = 0;
    bool unchanged = false;
    CHECK(reader.read(&frame, &seen_seq, &unchanged));
    CHECK(!unchanged && seen_seq == 1 && frame.width == 2 && frame.height == 2 &&
          frame.stride == 8 && frame.flags == 7 && frame.bytes == px1);
    // Reading again with same seen_seq skips copy cleanly.
    CHECK(!reader.read(&frame, &seen_seq, &unchanged));
    CHECK(unchanged);
    // Second write flips slot and advances seq.
    const std::vector<uint8_t> px2(16, 0x3C);
    uint64_t seq2 = 0;
    CHECK(writer.write(2, 2, 8, winome::WorkerPixelFormat::Bgra8,
                       px2.data(), static_cast<uint32_t>(px2.size()), 9, &seq2));
    CHECK(seq2 == 2);
    CHECK(reader.read(&frame, &seen_seq, &unchanged));
    CHECK(!unchanged && seen_seq == 2 &&
          frame.format == winome::WorkerPixelFormat::Bgra8 && frame.bytes == px2);
    reader.close();
    writer.close();

    // 4. End-to-end live winome-worker.exe tests (echo, events, SHM, crash
    //    auto-respawn, heartbeat hang-kill, and circuit-breaker trip/reset).
    const std::wstring worker_path = winome::resolve_worker_executable_path();
    CHECK(GetFileAttributesW(worker_path.c_str()) != INVALID_FILE_ATTRIBUTES);

    std::mutex ev_mu;
    std::condition_variable ev_cv;
    std::string last_ev_name, last_ev_data;

    std::mutex state_mu;
    std::vector<std::pair<winome::WorkerState, std::string>> state_log;

    winome::WorkerDomainConfig wcfg;
    wcfg.domain = "echo";
    wcfg.worker_exe_override = worker_path;
    wcfg.max_memory_mb = 64;
    wcfg.heartbeat_interval_ms = 120;
    wcfg.heartbeat_timeout_ms = 150;
    wcfg.max_missed_heartbeats = 2;
    wcfg.crash_trip_threshold = 3;
    wcfg.crash_trip_window_ms = 60000;
    wcfg.restart_backoff_base_ms = 50;
    wcfg.restart_backoff_max_ms = 200;
    wcfg.on_state_changed = [&](winome::WorkerState st, const std::string& detail) {
      std::lock_guard<std::mutex> lk(state_mu);
      state_log.emplace_back(st, detail);
    };
    wcfg.on_event = [&](const std::string& name, const std::string& data) {
      std::lock_guard<std::mutex> lk(ev_mu);
      last_ev_name = name;
      last_ev_data = data;
      ev_cv.notify_all();
    };

    winome::WorkerDomainClient client;
    CHECK(client.start(wcfg));
    CHECK(client.wait_until_running(4000));

    // Verify RPC echo + registry listing.
    std::string resp_data, resp_err;
    CHECK(client.request_sync("echo", "{\"msg\":\"hello-worker\"}", &resp_data, &resp_err, 2000));
    std::string echoed;
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "hello-worker");
    const std::string list_json = winome::worker_supervisor_list_json();
    CHECK(list_json.find("\"domain\":\"echo\"") != std::string::npos);

    // Slow primary-pipe RPC (>5x heartbeat interval) must NOT starve heartbeats
    // or trigger a false heartbeat_hang_timeout kill.
    const auto h_before_slow = client.health();
    CHECK(client.request_sync("echo", "{\"msg\":\"slow-ok\",\"sleep_ms\":750}",
                              &resp_data, &resp_err, 4000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "slow-ok");
    const auto h_after_slow = client.health();
    CHECK(h_after_slow.hang_kills == h_before_slow.hang_kills);
    CHECK(h_after_slow.generation == h_before_slow.generation);

    // Verify async event push from worker -> shell.
    CHECK(client.send_async("emit_event", "{\"event\":\"demo.tick\",\"value\":\"ok42\"}"));
    {
      std::unique_lock<std::mutex> lk(ev_mu);
      CHECK(ev_cv.wait_for(lk, std::chrono::milliseconds(2000),
                           [&] { return last_ev_name == "demo.tick"; }));
      std::string v;
      CHECK(winome::worker_json_get_string(last_ev_data, "value", &v) && v == "ok42");
    }

    // Verify cross-process SHM pixel transfer from worker -> shell.
    CHECK(client.request_sync("shm_write", "{\"width\":4,\"height\":4,\"fill\":119}",
                              &resp_data, &resp_err, 2000));
    std::string worker_shm_utf8;
    CHECK(winome::worker_json_get_string(resp_data, "shm_name", &worker_shm_utf8) &&
          !worker_shm_utf8.empty());
    std::wstring worker_shm_w(worker_shm_utf8.begin(), worker_shm_utf8.end());
    winome::WorkerShmDoubleBuffer cross_reader;
    CHECK(cross_reader.open_read_only(worker_shm_w));
    winome::WorkerShmFrame cross_frame;
    CHECK(cross_reader.read(&cross_frame));
    CHECK(cross_frame.width == 4 && cross_frame.height == 4 &&
          cross_frame.bytes.size() == 64 && cross_frame.bytes[0] == 119 &&
          cross_frame.bytes[63] == 119);
    cross_reader.close();

    // Verify automatic respawn after worker crash.
    const auto h_before_crash = client.health();
    CHECK(h_before_crash.pid != 0 && h_before_crash.generation == 1);
    (void)client.send_async("fault.crash", "{}");
    bool respawned_after_crash = false;
    for (int i = 0; i < 60; ++i) {
      Sleep(50);
      const auto h = client.health();
      if (h.state == winome::WorkerState::Running &&
          h.generation > h_before_crash.generation) {
        respawned_after_crash = true;
        break;
      }
    }
    CHECK(respawned_after_crash);
    CHECK(client.request_sync("echo", "{\"msg\":\"after-crash\"}", &resp_data, &resp_err, 2000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "after-crash");

    // Verify heartbeat hang detection kills frozen worker & respawns cleanly,
    // without emitting a duplicate empty-detail Restarting transition.
    {
      std::lock_guard<std::mutex> lk(state_mu);
      state_log.clear();
    }
    const auto h_before_hang = client.health();
    (void)client.send_async("fault.hang", "{}");
    bool recovered_from_hang = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = client.health();
      if (h.state == winome::WorkerState::Running &&
          h.generation > h_before_hang.generation && h.hang_kills >= 1) {
        recovered_from_hang = true;
        break;
      }
    }
    CHECK(recovered_from_hang);
    {
      std::lock_guard<std::mutex> lk(state_mu);
      int restarting_count = 0;
      bool had_empty_restarting = false;
      for (const auto& entry : state_log) {
        if (entry.first == winome::WorkerState::Restarting) {
          ++restarting_count;
          if (entry.second.empty())
            had_empty_restarting = true;
        }
      }
      CHECK(restarting_count == 1);
      CHECK(!had_empty_restarting);
    }
    CHECK(client.request_sync("echo", "{\"msg\":\"after-hang\"}", &resp_data, &resp_err, 2000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "after-hang");

    // Third fault inside 60s window trips the circuit breaker; reset_breaker() recovers.
    (void)client.send_async("fault.crash", "{}");
    bool tripped = false;
    for (int i = 0; i < 60; ++i) {
      Sleep(50);
      if (client.health().state == winome::WorkerState::Tripped) {
        tripped = true;
        break;
      }
    }
    CHECK(tripped);
    CHECK(client.reset_breaker());
    CHECK(client.wait_until_running(4000));
    CHECK(client.request_sync("echo", "{\"msg\":\"after-reset\"}", &resp_data, &resp_err, 2000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "after-reset");

    client.stop();
    CHECK(client.health().state == winome::WorkerState::Stopped);

    // Verify automatic circuit-breaker cooldown recovery when trip_cooldown_ms > 0.
    {
      winome::WorkerDomainConfig ccfg;
      ccfg.domain = "echo";
      ccfg.worker_exe_override = winome::resolve_worker_executable_path();
      ccfg.max_memory_mb = 64;
      ccfg.heartbeat_interval_ms = 200;
      ccfg.heartbeat_timeout_ms = 300;
      ccfg.max_missed_heartbeats = 2;
      ccfg.restart_backoff_base_ms = 50;
      ccfg.crash_trip_threshold = 1;
      ccfg.crash_trip_window_ms = 60000;
      ccfg.trip_cooldown_ms = 350;

      winome::WorkerDomainClient auto_client;
      CHECK(auto_client.start(ccfg));
      CHECK(auto_client.wait_until_running(4000));
      const auto h0 = auto_client.health();
      (void)auto_client.send_async("fault.crash", "{}");
      bool saw_tripped = false;
      bool auto_recovered = false;
      for (int i = 0; i < 100; ++i) {
        Sleep(40);
        const auto h = auto_client.health();
        if (h.state == winome::WorkerState::Tripped)
          saw_tripped = true;
        if (saw_tripped && h.state == winome::WorkerState::Running &&
            h.generation > h0.generation) {
          auto_recovered = true;
          break;
        }
      }
      CHECK(saw_tripped);
      CHECK(auto_recovered);
      std::string cd, ce, cecho;
      CHECK(auto_client.request_sync("echo", "{\"msg\":\"after-cooldown\"}",
                                     &cd, &ce, 2000));
      CHECK(winome::worker_json_get_string(cd, "echo", &cecho) &&
            cecho == "after-cooldown");
      auto_client.stop();
    }
  }

  // --- Phase 1: Out-of-process "system" worker domain & JSON array tests ---
  {
    std::vector<std::string> arr;
    CHECK(winome::worker_json_split_array("[]", &arr) && arr.empty());
    CHECK(winome::worker_json_split_array("[{\"a\":1},{\"b\":\"x,y\"},[2,3]]", &arr) &&
          arr.size() == 3 && arr[0] == "{\"a\":1}" &&
          arr[1] == "{\"b\":\"x,y\"}" && arr[2] == "[2,3]");

    std::mutex sys_mu;
    std::condition_variable sys_cv;
    bool got_status = false;
    bool got_notifs = false;
    std::string status_payload;

    winome::WorkerDomainConfig scfg;
    scfg.domain = "system";
    scfg.worker_exe_override = winome::resolve_worker_executable_path();
    scfg.max_memory_mb = 96;
    scfg.heartbeat_interval_ms = 500;
    scfg.heartbeat_timeout_ms = 1000;
    scfg.max_missed_heartbeats = 3;
    scfg.restart_backoff_base_ms = 80;
    scfg.on_event = [&](const std::string& name, const std::string& data) {
      std::lock_guard<std::mutex> lk(sys_mu);
      if (name == "system.status") {
        got_status = true;
        status_payload = data;
      } else if (name == "system.notifications") {
        got_notifs = true;
      }
      sys_cv.notify_all();
    };

    winome::WorkerDomainClient sys_client;
    CHECK(sys_client.start(scfg));
    CHECK(sys_client.wait_until_running(4000));
    {
      std::unique_lock<std::mutex> lk(sys_mu);
      CHECK(sys_cv.wait_for(lk, std::chrono::milliseconds(5000),
                            [&] { return got_status; }));
    }
    bool theme_ok = false;
    CHECK(winome::worker_json_get_bool(status_payload, "theme_ok", &theme_ok));

    std::string resp_data, resp_err;
    CHECK(sys_client.request_sync("system.refresh", "{}", &resp_data, &resp_err, 2000));

    // Crash the system worker and verify clean auto-respawn.
    const auto before = sys_client.health();
    (void)sys_client.send_async("fault.crash", "{}");
    bool respawned = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = sys_client.health();
      if (h.state == winome::WorkerState::Running && h.generation > before.generation) {
        respawned = true;
        break;
      }
    }
    CHECK(respawned);
    CHECK(sys_client.request_sync("system.refresh", "{}", &resp_data, &resp_err, 2000));
    sys_client.stop();
    CHECK(sys_client.health().state == winome::WorkerState::Stopped);
  }

  // --- Phase 2: Out-of-process "explorer" worker domain (VD + Systray) ---
  {
    winome::WorkerDomainConfig ecfg;
    ecfg.domain = "explorer";
    ecfg.worker_exe_override = winome::resolve_worker_executable_path();
    ecfg.max_memory_mb = 96;
    ecfg.heartbeat_interval_ms = 500;
    ecfg.heartbeat_timeout_ms = 1000;
    ecfg.max_missed_heartbeats = 3;
    ecfg.restart_backoff_base_ms = 80;

    winome::WorkerDomainClient exp_client;
    CHECK(exp_client.start(ecfg));
    CHECK(exp_client.wait_until_running(4000));

    std::string resp_data, resp_err;
    CHECK(exp_client.request_sync("systray.inspect", "{}", &resp_data, &resp_err, 3000));
    std::string tray_json;
    CHECK(winome::worker_json_get_string(resp_data, "json", &tray_json) &&
          !tray_json.empty());

    CHECK(exp_client.request_sync("vd.probe_now", "{}", &resp_data, &resp_err, 2000));

    // Crash the explorer worker and verify clean auto-respawn.
    const auto before = exp_client.health();
    (void)exp_client.send_async("fault.crash", "{}");
    bool respawned = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = exp_client.health();
      if (h.state == winome::WorkerState::Running && h.generation > before.generation) {
        respawned = true;
        break;
      }
    }
    CHECK(respawned);
    CHECK(exp_client.request_sync("systray.inspect", "{}", &resp_data, &resp_err, 3000));
    exp_client.stop();
    CHECK(exp_client.health().state == winome::WorkerState::Stopped);
  }

  // --- Phase 3: Out-of-process "media" worker domain (AppIndex + SHM icons + WGC) ---
  {
    std::mutex med_mu;
    std::condition_variable med_cv;
    bool got_apps = false;
    std::string apps_payload;

    winome::WorkerDomainConfig mcfg;
    mcfg.domain = "media";
    mcfg.worker_exe_override = winome::resolve_worker_executable_path();
    mcfg.max_memory_mb = 256;
    mcfg.heartbeat_interval_ms = 500;
    mcfg.heartbeat_timeout_ms = 1000;
    mcfg.max_missed_heartbeats = 3;
    mcfg.restart_backoff_base_ms = 80;
    mcfg.on_event = [&](const std::string& name, const std::string& data) {
      if (name == "media.app_index") {
        std::lock_guard<std::mutex> lk(med_mu);
        got_apps = true;
        apps_payload = data;
        med_cv.notify_all();
      }
    };

    winome::WorkerDomainClient med_client;
    CHECK(med_client.start(mcfg));
    CHECK(med_client.wait_until_running(4000));
    {
      std::unique_lock<std::mutex> lk(med_mu);
      CHECK(med_cv.wait_for(lk, std::chrono::milliseconds(8000),
                            [&] { return got_apps; }));
    }
    uint64_t rev = 0;
    CHECK(winome::worker_json_get_uint64(apps_payload, "revision", &rev) && rev >= 1);

    // Decode notepad.exe icon out-of-process and read raw BGRA pixels via SHM.
    std::string resp_data, resp_err;
    CHECK(med_client.request_sync(
        "media.decode_path_icon",
        "{\"path\":\"C:\\\\Windows\\\\System32\\\\notepad.exe\",\"size\":48}",
        &resp_data, &resp_err, 3000));
    bool dec_ok = false;
    std::string icon_shm_utf8;
    CHECK(winome::worker_json_get_bool(resp_data, "ok", &dec_ok) && dec_ok);
    CHECK(winome::worker_json_get_string(resp_data, "shm_name", &icon_shm_utf8) &&
          !icon_shm_utf8.empty());
    std::wstring icon_shm_w(icon_shm_utf8.begin(), icon_shm_utf8.end());
    winome::WorkerShmDoubleBuffer icon_reader;
    CHECK(icon_reader.open_read_only(icon_shm_w));
    winome::WorkerShmFrame icon_frame;
    CHECK(icon_reader.read(&icon_frame) && icon_frame.width > 0 &&
          icon_frame.height > 0 && !icon_frame.bytes.empty());
    icon_reader.close();

    // Crash the media worker and verify clean auto-respawn.
    const auto before = med_client.health();
    (void)med_client.send_async("fault.crash", "{}");
    bool respawned = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = med_client.health();
      if (h.state == winome::WorkerState::Running && h.generation > before.generation) {
        respawned = true;
        break;
      }
    }
    CHECK(respawned);
    CHECK(med_client.request_sync("media.lw_stop", "{}", &resp_data, &resp_err, 2000));
    med_client.stop();
    CHECK(med_client.health().state == winome::WorkerState::Stopped);
  }

  // --- Phase 4: Worker CLI protocol & IPC dispatch tests ---
  {
    std::string req_json, err;
    CHECK(winome::ctl::ctl_build_request_json({"inspect", "workers"}, &req_json, &err));
    CHECK(req_json == "{\"cmd\":\"inspect.workers\"}");
    CHECK(winome::ctl::ctl_build_request_json({"worker", "list"}, &req_json, &err));
    CHECK(req_json == "{\"cmd\":\"worker.list\"}");
    CHECK(winome::ctl::ctl_build_request_json({"worker", "restart", "system"}, &req_json, &err));
    CHECK(req_json.find("\"cmd\":\"worker.restart\"") != std::string::npos &&
          req_json.find("\"name\":\"system\"") != std::string::npos);
    CHECK(winome::ctl::ctl_build_request_json({"worker", "reset", "explorer"}, &req_json, &err));
    CHECK(req_json.find("\"cmd\":\"worker.reset\"") != std::string::npos);
    CHECK(winome::ctl::ctl_build_request_json({"worker", "inject-hang", "media"}, &req_json, &err));
    CHECK(req_json.find("\"cmd\":\"worker.inject_hang\"") != std::string::npos);

    winome::IpcCallbacks ipc_cbs{};
    const std::string st_resp = winome::ipc_dispatch_request_json("{\"cmd\":\"status\"}", ipc_cbs);
    CHECK(st_resp.find("\"workers\":[") != std::string::npos);
    const std::string wk_resp = winome::ipc_dispatch_request_json("{\"cmd\":\"inspect.workers\"}", ipc_cbs);
    CHECK(wk_resp.find("\"ok\":true,\"result\":[") != std::string::npos);
  }

  // --- Phase 5: Cross-process reusable shared backend service tests ---
  {
    // 1. Naming & namespace sanitization helpers.
    CHECK(winome::worker_service_pipe_name("system") ==
          L"\\\\.\\pipe\\WINOME_Service_system");
    CHECK(winome::worker_service_pipe_name("system", "stage4_test") ==
          L"\\\\.\\pipe\\WINOME_Service_stage4_test_system");
    CHECK(winome::worker_service_mutex_name("media", "ns1") ==
          L"Local\\WINOME_ServiceMutex_ns1_media");

    const std::string sup_ns =
        "sup_" + std::to_string(GetCurrentProcessId());

    // 2. Host-supervised worker exposing a multi-client shared service pipe.
    std::atomic<int> host_events{0};
    winome::WorkerDomainConfig sup_cfg;
    sup_cfg.domain = "echo";
    sup_cfg.expose_shared_service = true;
    sup_cfg.service_namespace = sup_ns;
    sup_cfg.heartbeat_interval_ms = 500;
    sup_cfg.heartbeat_timeout_ms = 1000;
    sup_cfg.on_event = [&](const std::string& ev, const std::string&) {
      if (ev == "test.shared")
        host_events.fetch_add(1, std::memory_order_relaxed);
    };

    winome::WorkerDomainClient host;
    CHECK(host.start(sup_cfg));
    CHECK(host.wait_until_running(5000));
    const DWORD worker_pid = host.health().pid;
    CHECK(worker_pid != 0);

    std::atomic<int> c1_events{0};
    std::atomic<int> c2_events{0};
    std::string c1_last_val;
    std::mutex ev_mu;

    winome::WorkerServiceConnectOptions opt1;
    opt1.domain = "echo";
    opt1.service_namespace = sup_ns;
    opt1.connect_timeout_ms = 3000;
    opt1.on_event = [&](const std::string& ev, const std::string& data) {
      if (ev == "test.shared") {
        std::string v;
        (void)winome::worker_json_get_string(data, "value", &v);
        std::lock_guard<std::mutex> lk(ev_mu);
        c1_last_val = v;
        c1_events.fetch_add(1, std::memory_order_relaxed);
      }
    };

    winome::WorkerServiceConnectOptions opt2 = opt1;
    opt2.on_event = [&](const std::string& ev, const std::string&) {
      if (ev == "test.shared")
        c2_events.fetch_add(1, std::memory_order_relaxed);
    };

    winome::WorkerServiceClient svc1;
    winome::WorkerServiceClient svc2;
    std::string err;
    CHECK(svc1.connect(opt1, &err));
    CHECK(svc2.connect(opt2, &err));

    winome::WorkerServiceInfo info{};
    CHECK(svc1.query_info(&info, &err, 2000));
    CHECK(info.domain == "echo");
    CHECK(info.mode == "supervised");
    CHECK(info.pid == worker_pid);
    CHECK(info.clients >= 2);

    std::string d1, d2;
    CHECK(svc1.request_sync("echo", "{\"msg\":\"from-c1\"}", &d1, &err, 2000));
    CHECK(svc2.request_sync("echo", "{\"msg\":\"from-c2\"}", &d2, &err, 2000));
    CHECK(d1.find("from-c1") != std::string::npos);
    CHECK(d2.find("from-c2") != std::string::npos);

    // Security boundary: secondary clients cannot terminate/crash host worker.
    err.clear();
    CHECK(!svc1.request_sync("shutdown", "{}", nullptr, &err, 2000));
    CHECK(err == "forbidden_for_shared_client");
    err.clear();
    CHECK(!svc1.request_sync("fault.crash", "{}", nullptr, &err, 2000));
    CHECK(err == "forbidden_for_shared_client");
    CHECK(host.health().state == winome::WorkerState::Running);

    // Event pub/sub fan-out from host-supervised worker to both clients.
    CHECK(svc1.subscribe({"test.shared"}, &err, 2000));
    CHECK(svc2.subscribe({"*"}, &err, 2000));
    std::string emit_resp;
    CHECK(host.request_sync(
        "emit_event", "{\"event\":\"test.shared\",\"value\":\"fanout-1\"}",
        &emit_resp, &err, 2000));
    for (int i = 0; i < 40 && (c1_events.load() < 1 || c2_events.load() < 1); ++i)
      Sleep(25);
    CHECK(host_events.load() >= 1);
    CHECK(c1_events.load() == 1);
    CHECK(c2_events.load() == 1);
    {
      std::lock_guard<std::mutex> lk(ev_mu);
      CHECK(c1_last_val == "fanout-1");
    }

    // Unsubscribing c1 stops further events to c1 while c2 still receives them.
    CHECK(svc1.unsubscribe(&err, 2000));
    CHECK(host.request_sync(
        "emit_event", "{\"event\":\"test.shared\",\"value\":\"fanout-2\"}",
        &emit_resp, &err, 2000));
    for (int i = 0; i < 40 && c2_events.load() < 2; ++i)
      Sleep(25);
    Sleep(50);
    CHECK(c1_events.load() == 1);
    CHECK(c2_events.load() == 2);

    svc1.disconnect();
    svc2.disconnect();
    host.stop();
    CHECK(host.health().state == winome::WorkerState::Stopped);

    // 3. Standalone --serve mode (independent of winome.exe): auto-spawn once,
    // reuse across two independent clients, invoke real `system` backend op,
    // and cleanly shut down.
    const std::string sa_ns =
        "sa_" + std::to_string(GetCurrentProcessId());
    winome::WorkerServiceConnectOptions sa_opt1;
    sa_opt1.domain = "system";
    sa_opt1.service_namespace = sa_ns;
    sa_opt1.auto_spawn_standalone = true;
    sa_opt1.standalone_idle_exit_sec = 30;
    sa_opt1.connect_timeout_ms = 5000;

    winome::WorkerServiceClient sa1;
    CHECK(sa1.connect(sa_opt1, &err));
    winome::WorkerServiceInfo sa_info1{};
    CHECK(sa1.query_info(&sa_info1, &err, 2000));
    CHECK(sa_info1.domain == "system");
    CHECK(sa_info1.mode == "standalone");
    CHECK(sa_info1.pid > 0);
    CHECK(sa_info1.parent_pid == 0);

    std::string audio_json;
    CHECK(sa1.request_sync("audio.outputs", "{}", &audio_json, &err, 3000));
    CHECK(audio_json.find("\"devices\":[") != std::string::npos);

    // Second independent client attaches to the same running standalone worker.
    winome::WorkerServiceConnectOptions sa_opt2;
    sa_opt2.domain = "system";
    sa_opt2.service_namespace = sa_ns;
    sa_opt2.auto_spawn_standalone = false;
    sa_opt2.connect_timeout_ms = 3000;

    winome::WorkerServiceClient sa2;
    CHECK(sa2.connect(sa_opt2, &err));
    winome::WorkerServiceInfo sa_info2{};
    CHECK(sa2.query_info(&sa_info2, &err, 2000));
    CHECK(sa_info2.pid == sa_info1.pid);
    CHECK(sa_info2.clients >= 2);

    // Cleanly shut down standalone daemon so no background process lingers.
    std::string shut_resp;
    CHECK(sa1.request_sync("shutdown", "{}", &shut_resp, &err, 2000));
    sa2.disconnect();
    sa1.disconnect();
  }

  // --- Regression tests for 2026-12-02 test report (N1, P1-1) ---
  {
    // P1-1: overview-bench must end with two esc_os (APP_GRID -> PICKER -> HIDDEN)
    // so multi-repeat runs never invert phase.
    std::vector<std::string> bench_steps;
    std::string bench_err;
    CHECK(winome::ipc_expand_dev_test_steps("", "overview-bench", 450,
                                            &bench_steps, &bench_err));
    CHECK(bench_steps.size() == 7);
    if (bench_steps.size() == 7) {
      CHECK(bench_steps[0] == "win_tap_os");
      CHECK(bench_steps[2] == "win_tap_os");
      CHECK(bench_steps[4] == "esc_os");
      CHECK(bench_steps[6] == "esc_os");
    }

    // N1: background_apps_init() must NOT enter an infinite detached-thread
    // self-triggering refresh loop or leak Win32 Event handles while idle.
    DWORD handles_before = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_before);
    winome::background_apps_init();
    // Pump GLib main context for 700ms so any runaway g_idle_add loop would
    // fire dozens of times and leak >50 Event handles.
    const auto pump_end =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    while (std::chrono::steady_clock::now() < pump_end) {
      while (g_main_context_iteration(nullptr, FALSE)) {}
      Sleep(15);
    }
    DWORD handles_mid = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_mid);
    // Pump another 500ms after initial refresh settled; handle count must stay flat.
    const auto pump_end2 =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < pump_end2) {
      while (g_main_context_iteration(nullptr, FALSE)) {}
      Sleep(15);
    }
    DWORD handles_after = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_after);
    winome::background_apps_shutdown();
    const long long delta_steady =
        static_cast<long long>(handles_after) - static_cast<long long>(handles_mid);
    CHECK(delta_steady < 20);
    (void)handles_before;

    // Overview live-watch shell-cloak suppression: pure DWM_CLOAKED_SHELL (0x2)
    // flips after switching workspaces must not trigger spurious rebuilds, while
    // app cloak (0x1), minimize, monitor moves, or add/remove still trigger.
    const HWND h1 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    const HWND h2 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1002));
    const HMONITOR m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2001));
    const HMONITOR m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2002));
    std::vector<winome::OverviewWindowStamp> st_before = {
        {h1, m1, false, 0x0u},
        {h2, m1, false, 0x2u},
    };
    std::vector<winome::OverviewWindowStamp> st_after_ws_switch = {
        {h1, m1, false, 0x2u},
        {h2, m1, false, 0x0u},
    };
    CHECK(winome::overview_window_stamps_changed(st_before, st_after_ws_switch));
    CHECK(!winome::overview_window_stamps_changed_ignoring_shell_cloak(
        st_before, st_after_ws_switch));
    std::vector<winome::OverviewWindowStamp> st_app_cloak = {
        {h1, m1, false, 0x1u},
        {h2, m1, false, 0x2u},
    };
    CHECK(winome::overview_window_stamps_changed_ignoring_shell_cloak(
        st_before, st_app_cloak));
    std::vector<winome::OverviewWindowStamp> st_mon_move = {
        {h1, m2, false, 0x0u},
        {h2, m1, false, 0x2u},
    };
    CHECK(winome::overview_window_stamps_changed_ignoring_shell_cloak(
        st_before, st_mon_move));
  }

  // --- Media OSD (gnome-shell osdWindow.js / barLevel.js), Win11 flyout
  //     restore classification, and WMI hardware brightness backend ---
  {
    // 1. GNOME Shell volume icon thresholds & mute semantics.
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.0, false),
                      "audio-volume-muted-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.6, true),
                      "audio-volume-muted-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.15, false),
                      "audio-volume-low-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.50, false),
                      "audio-volume-medium-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.90, false),
                      "audio-volume-high-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(1.25, false),
                      "audio-volume-overamplified-symbolic") == 0);

    CHECK(std::fabs(winome::osd_effective_volume_level(0.75, true) - 0.0) < 1e-6);
    CHECK(std::fabs(winome::osd_effective_volume_level(0.75, false) - 0.75) < 1e-6);
    CHECK(std::fabs(winome::osd_effective_volume_level(1.5, false, 1.0) - 1.0) < 1e-6);

    // 2. BarLevel active fill geometry (radius = height/2 = 3px on 160x6px bar).
    CHECK(std::fabs(winome::osd_bar_fill_end_x(160.0, 6.0, 0.0) - 0.0) < 1e-6);
    CHECK(std::fabs(winome::osd_bar_fill_end_x(160.0, 6.0, 0.5) - 80.0) < 1e-6);
    CHECK(std::fabs(winome::osd_bar_fill_end_x(160.0, 6.0, 1.0) - 157.0) < 1e-6);

    // 3. Quick Settings local-write OSD suppression window.
    CHECK(!winome::osd_should_suppress_local_write(1000000, 0));
    CHECK(winome::osd_should_suppress_local_write(1200000, 1000000));
    CHECK(!winome::osd_should_suppress_local_write(1700000, 1000000));

    // 4. Win11 XAML Islands child window classification & hardware OSD rect.
    CHECK(winome::is_xaml_island_child_class(
        L"Windows.UI.Composition.DesktopWindowContentBridge"));
    CHECK(winome::is_xaml_island_child_class(
        L"windows.ui.input.inputsite.windowclass"));
    CHECK(!winome::is_xaml_island_child_class(L"XamlExplorerHostIslandWindow"));
    CHECK(!winome::is_xaml_island_child_class(nullptr));

    const RECT mon_1080 = {0, 0, 1920, 1080};
    const RECT osd_pill = {840, 930, 1080, 1000};
    const RECT quick_settings_corner = {1520, 560, 1900, 1040};
    const RECT fullscreen_tv = {0, 0, 1920, 1080};
    CHECK(winome::is_hardware_osd_flyout_rect(osd_pill, mon_1080));
    CHECK(!winome::is_hardware_osd_flyout_rect(quick_settings_corner, mon_1080));
    CHECK(!winome::is_hardware_osd_flyout_rect(fullscreen_tv, mon_1080));
    const RECT parked_osd = {-32000, -32000, -31760, -31930};
    const RECT left_monitor_osd = {-1080, 930, -840, 1000};
    CHECK(winome::is_offscreen_parked_rect(parked_osd));
    CHECK(!winome::is_offscreen_parked_rect(osd_pill));
    CHECK(!winome::is_offscreen_parked_rect(left_monitor_osd));

    // Group dismissal removes all items in one generation increment and does
    // not touch other notification groups.
    winome::notify_shell("GroupA-1", "Body 1", "TestGroupA");
    winome::notify_shell("GroupA-2", "Body 2", "TestGroupA");
    winome::notify_shell("GroupB-1", "Body 3", "TestGroupB");
    const uint64_t gen_before = winome::notifications_generation();
    std::string gkey_owned = "TestGroupA";
    winome::notifications_dismiss_group(gkey_owned);
    CHECK(winome::notifications_generation() == gen_before + 1);
    const auto remaining = winome::notifications_get_all();
    bool saw_a = false;
    bool saw_b = false;
    for (const auto& n : remaining) {
      if (n.app_name == "TestGroupA") saw_a = true;
      if (n.app_name == "TestGroupB") saw_b = true;
    }
    CHECK(!saw_a);
    CHECK(saw_b);
    winome::notifications_dismiss_group("TestGroupB");

    // Rapid workspace move hotkey coalescing.
    CHECK(winome::coalesce_workspace_move_target(0, 4, +3) == 3);
    CHECK(winome::coalesce_workspace_move_target(0, 4, +10) == 3);
    CHECK(winome::coalesce_workspace_move_target(2, 4, -5) == 0);
    CHECK(winome::coalesce_workspace_move_target(1, 4, 0) == 1);
    CHECK(winome::coalesce_workspace_move_target(-1, 4, +1) == -1);
    CHECK(winome::coalesce_workspace_move_target(0, 0, +1) == -1);

    // First workspace switch after startup / after closing Overview must show.
    {
      int tracked = -1;
      // Initial startup snapshot seeds tracked index without showing OSD.
      CHECK(!winome::osd_evaluate_workspace_transition(&tracked, 2, 0, false));
      CHECK(tracked == 0);
      // Very first switch outside Overview shows immediately.
      CHECK(winome::osd_evaluate_workspace_transition(&tracked, 2, 1, false));
      CHECK(tracked == 1);
      // Switch inside Overview suppresses OSD while keeping tracked index synced.
      CHECK(!winome::osd_evaluate_workspace_transition(&tracked, 2, 0, true));
      CHECK(tracked == 0);
      // Very first switch after closing Overview shows immediately (not swallowed).
      CHECK(winome::osd_evaluate_workspace_transition(&tracked, 2, 1, false));
      CHECK(tracked == 1);
      // Redundant duplicate notification for same workspace does not re-show.
      CHECK(!winome::osd_evaluate_workspace_transition(&tracked, 2, 1, false));
    }

    // 5. Brightness read (LCD / WMI / DXVA2) & clean watcher teardown.
    double cur_b = -1.0;
    const bool got_b = winome::get_brightness(&cur_b);
    if (got_b) {
      CHECK(cur_b >= 0.0 && cur_b <= 1.0);
      double nb_b = -1.0;
      CHECK(winome::get_brightness_nonblocking(&nb_b));
      CHECK(nb_b >= 0.0 && nb_b <= 1.0);
    }
    winome::stop_brightness_worker();

    // 6. DWM thumbnail border crop & viewport clipping (exact window rect match).
    {
      // Maximized Win11 window: 8px invisible frame on all 4 sides.
      RECT src{};
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{-8, 24, 1928, 1088}, RECT{0, 32, 1920, 1080}, SIZE{1936, 1064}, &src));
      CHECK(src.left == 8 && src.top == 8 && src.right == 1928 && src.bottom == 1056);

      // Restored Win11 window: 7px invisible resize border on L/R/B only.
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{93, 100, 1407, 907}, RECT{100, 100, 1400, 900}, SIZE{1314, 807}, &src));
      CHECK(src.left == 7 && src.top == 0 && src.right == 1307 && src.bottom == 800);

      // Borderless fullscreen: zero border margins -> full source rect.
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{0, 0, 1920, 1080}, RECT{0, 0, 1920, 1080}, SIZE{1920, 1080}, &src));
      CHECK(src.left == 0 && src.top == 0 && src.right == 1920 && src.bottom == 1080);

      // Win11 case where DwmQueryThumbnailSourceSize reports ext_w x ext_h
      // while DWM_TNP_RECTSOURCE is still anchored at GetWindowRect (0, 0):
      // must map ext_rect relative to win_rect so left shadow is skipped and
      // right rounded corner is preserved (not shifted right & clipped!).
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{-8, 24, 1928, 1088}, RECT{0, 32, 1920, 1080}, SIZE{1920, 1048}, &src));
      CHECK(src.left == 8 && src.top == 8 && src.right == 1928 && src.bottom == 1056);

      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{196, 182, 1649, 1039}, RECT{203, 182, 1642, 1032}, SIZE{1439, 850}, &src));
      CHECK(src.left == 7 && src.top == 0 && src.right == 1446 && src.bottom == 850);

      // Fullscreen window extending behind 32px top panel (dest.top = -32):
      // viewport clip keeps 1:1 scale without negative rcDestination.
      RECT cdest{}, csrc{};
      CHECK(winome::clip_dwm_thumbnail_to_viewport(
          RECT{0, -32, 1920, 1048}, RECT{0, 0, 1920, 1080}, 1920, 1048, &cdest, &csrc));
      CHECK(cdest.left == 0 && cdest.top == 0 && cdest.right == 1920 && cdest.bottom == 1048);
      CHECK(csrc.left == 0 && csrc.top == 32 && csrc.right == 1920 && csrc.bottom == 1080);

      // Completely off-screen workspace slot clips out cleanly.
      CHECK(!winome::clip_dwm_thumbnail_to_viewport(
          RECT{-1920, 0, -100, 1048}, RECT{0, 0, 1820, 1048}, 1920, 1048, &cdest, &csrc));

      // Drag resilience: rebuilds defer whenever a slot press/drag is active,
      // and mouse drags whose GTK gesture is cancelled while primary button is
      // still physically held continue via VBlank cursor polling.
      CHECK(!winome::should_defer_overview_rebuild_for_drag(false, -1));
      CHECK(winome::should_defer_overview_rebuild_for_drag(false, 0));
      CHECK(winome::should_defer_overview_rebuild_for_drag(true, 2));
      CHECK(winome::should_continue_drag_via_button_poll(true, true, true, false));
      CHECK(!winome::should_continue_drag_via_button_poll(false, true, true, false));
      CHECK(!winome::should_continue_drag_via_button_poll(true, false, true, false));
      CHECK(!winome::should_continue_drag_via_button_poll(true, true, false, false));
      CHECK(!winome::should_continue_drag_via_button_poll(true, true, true, true));
    }

    // 7. Per-monitor Z-order fullscreen resolution (unfocused / pre-existing
    //    fullscreen) & pre-existing maximized window workarea refit helpers.
    {
      const HMONITOR mon_a = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1001));
      const HMONITOR mon_b = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2002));

      // Empty / null inputs never report fullscreen.
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(mon_a, nullptr, 0));
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(nullptr, nullptr, 0));

      // Unfocused fullscreen window on mon_a while normal focused window sits
      // at the top of Z-order on mon_b: mon_a must hide, mon_b must stay visible.
      const winome::ZOrderFullscreenCandidate dual_items[] = {
          {mon_b, false, false},  // focused normal window on mon_b
          {mon_a, false, true},   // unfocused fullscreen window on mon_a
          {mon_b, false, true},   // buried fullscreen window beneath normal on mon_b
      };
      CHECK(winome::resolve_monitor_fullscreen_index_from_zorder(
                mon_a, dual_items, 3) == 1);
      CHECK(winome::resolve_monitor_fullscreen_from_zorder(mon_a, dual_items, 3));
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(mon_b, dual_items, 3));

      // Normal window above fullscreen window on the same monitor unblocks panel.
      const winome::ZOrderFullscreenCandidate obstructed_items[] = {
          {mon_a, false, false},
          {mon_a, false, true},
      };
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(
          mon_a, obstructed_items, 2));

      // Raised desktop view (Win+D) above fullscreen window unblocks all monitors.
      const winome::ZOrderFullscreenCandidate desktop_raised_items[] = {
          {nullptr, true, false},
          {mon_a, false, true},
      };
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(
          mon_a, desktop_raised_items, 2));

      // Immediate hide on startup skips the 80ms hide debounce.
      winome::FullscreenHysteresisTracker h_imm(80);
      winome::FullscreenEvalInput in_imm{};
      in_imm.now_ms = 1000;
      in_imm.raw_fullscreen_mon = mon_a;
      in_imm.immediate_hide = true;
      const auto res_imm = h_imm.step(in_imm);
      CHECK(res_imm.effective_fullscreen_mon == mon_a);
      CHECK(!res_imm.schedule_hide_timer);

      // Normal runtime fullscreen entry still respects hide debounce.
      winome::FullscreenHysteresisTracker h_deb(80);
      winome::FullscreenEvalInput in_deb{};
      in_deb.now_ms = 1000;
      in_deb.raw_fullscreen_mon = mon_a;
      in_deb.immediate_hide = false;
      const auto res_deb = h_deb.step(in_deb);
      CHECK(res_deb.effective_fullscreen_mon == nullptr);
      CHECK(res_deb.schedule_hide_timer);

      // Pre-existing maximized window refit checks.
      const RECT mon_rect{0, 0, 1920, 1080};
      const RECT new_work{0, 32, 1920, 1080};
      const RECT old_max_frame{0, 0, 1920, 1032};
      const RECT old_max_raw{-8, -8, 1928, 1040};

      // Stale pre-existing maximized standard window must be refitted.
      CHECK(winome::should_refit_maximized_window_to_workarea(
          old_max_frame, mon_rect, new_work, true, true));
      const RECT refit_raw = winome::compute_maximized_refit_raw_rect(
          old_max_raw, old_max_frame, new_work);
      CHECK(refit_raw.left == -8 && refit_raw.top == 24 &&
            refit_raw.right == 1928 && refit_raw.bottom == 1088);

      // Window with top already at 32 but stale bottom taskbar gap (1032) refits.
      CHECK(winome::should_refit_maximized_window_to_workarea(
          RECT{0, 32, 1920, 1032}, mon_rect, new_work, true, true));

      // Already-fitted maximized window is left untouched.
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          RECT{0, 32, 1920, 1080}, mon_rect, new_work, true, true));

      // Borderless fullscreen (no standard frame) and non-zoomed windows are
      // never touched by maximized refit.
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          mon_rect, mon_rect, new_work, true, false));
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          old_max_frame, mon_rect, new_work, false, true));
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          old_max_frame, mon_rect, mon_rect, true, true));

      // Clamps extreme or inverted border differences to [0, 20].
      const RECT clamped_raw = winome::compute_maximized_refit_raw_rect(
          RECT{-50, 10, 1980, 1020}, RECT{0, 0, 1920, 1032}, new_work);
      CHECK(clamped_raw.left == -20 && clamped_raw.top == 32 &&
            clamped_raw.right == 1940 && clamped_raw.bottom == 1080);

      // Per-edge padded incremental refit: UWP/WinUI/custom-chrome maximized
      // windows with pad_t == 0 (while pad_l/r/b == 11 on 150% DPI) must align
      // raw.top directly to work.top rather than sliding 11px under the top bar.
      const RECT sec_mon{-9, 1080, 1527, 3128};
      const RECT sec_work{-9, 1128, 1527, 3128};
      const RECT uwp_raw{-20, 1080, 1538, 3139};
      const RECT uwp_refit = winome::compute_incremental_maximized_refit_rect_padded(
          uwp_raw, sec_mon, sec_work, 11, 0, 11, 11, false);
      CHECK(uwp_refit.left == -20 && uwp_refit.top == 1128 &&
            uwp_refit.right == 1538 && uwp_refit.bottom == 3139);

      // Non-maximized snapped/arranged & trapped-titlebar window clamping:
      // 1) Chrome snapped to top half of portrait secondary monitor (-9,1080..2104)
      //    with DWM borders (9,0,9,9) trims top to work.top (1128) while keeping
      //    exact bottom seam (2104) with the tiled bottom-half window.
      RECT nonmax_out{};
      CHECK(winome::compute_non_maximized_workarea_clamp(
          RECT{-18, 1080, 1536, 2113}, RECT{-9, 1080, 1527, 2104},
          sec_mon, sec_work, /*is_arranged=*/true, /*framed=*/true, &nonmax_out));
      CHECK(nonmax_out.left == -18 && nonmax_out.top == 1128 &&
            nonmax_out.right == 1536 && nonmax_out.bottom == 2113);

      // 2) Left-half snapped window on primary monitor trims top from 0 -> 32.
      CHECK(winome::compute_non_maximized_workarea_clamp(
          RECT{-8, 0, 968, 1088}, RECT{0, 0, 960, 1080},
          mon_rect, new_work, /*is_arranged=*/true, /*framed=*/true, &nonmax_out));
      CHECK(nonmax_out.left == -8 && nonmax_out.top == 32 &&
            nonmax_out.right == 968 && nonmax_out.bottom == 1088);

      // 3) Floating framed window whose titlebar landed under the top bar shifts down.
      CHECK(winome::compute_non_maximized_workarea_clamp(
          RECT{92, 10, 908, 618}, RECT{100, 10, 900, 610},
          mon_rect, new_work, /*is_arranged=*/false, /*framed=*/true, &nonmax_out));
      CHECK(nonmax_out.left == 92 && nonmax_out.top == 32 &&
            nonmax_out.right == 908 && nonmax_out.bottom == 640);

      // 4) Cross-monitor window spanning upward onto stacked monitor above is untouched.
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          RECT{100, 600, 1000, 1600}, RECT{108, 600, 992, 1592},
          sec_mon, sec_work, /*is_arranged=*/false, /*framed=*/true, &nonmax_out));

      // 5) Frameless, full-monitor non-arranged, and already-below windows are untouched.
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          RECT{-18, 1080, 1536, 2113}, RECT{-9, 1080, 1527, 2104},
          sec_mon, sec_work, /*is_arranged=*/true, /*framed=*/false, &nonmax_out));
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          sec_mon, sec_mon, sec_mon, sec_work, /*is_arranged=*/false,
          /*framed=*/true, &nonmax_out));
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          RECT{-18, 1128, 1536, 2113}, RECT{-9, 1128, 1527, 2104},
          sec_mon, sec_work, /*is_arranged=*/true, /*framed=*/true, &nonmax_out));

      // Overview close animation must keep workarea/restack gate closed until
      // the window is actually unmapped, even after logical active/open flips
      // to false at the start of the 250ms close transition.
      CHECK(!winome::overview_blocks_workarea_or_restack(false, false, false, false));
      CHECK(winome::overview_blocks_workarea_or_restack(true, false, false, false));
      CHECK(winome::overview_blocks_workarea_or_restack(false, true, false, false));
      CHECK(winome::overview_blocks_workarea_or_restack(false, false, true, false));
      CHECK(winome::overview_blocks_workarea_or_restack(false, false, false, true));
      CHECK(winome::overview_view_requires_panel_visible(false, false, true));

      // Background unminimized fullscreen DX/borderless window detection:
      // accepts non-zoomed non-decorated fullscreen covering monitor, rejects
      // normal maximized desktop windows and partial rects.
      CHECK(winome::is_background_fullscreen_candidate(
          mon_rect, mon_rect, false, false));
      CHECK(winome::is_background_fullscreen_candidate(
          RECT{1, 1, 1919, 1079}, mon_rect, false, false));
      CHECK(!winome::is_background_fullscreen_candidate(
          mon_rect, mon_rect, true, false));
      CHECK(!winome::is_background_fullscreen_candidate(
          mon_rect, mon_rect, false, true));
      CHECK(!winome::is_background_fullscreen_candidate(
          RECT{0, 32, 1920, 1080}, mon_rect, false, false));

      // WorkareaAssertGuard with background fullscreen window present:
      // allows initial apply once (startup), then defers subsequent Explorer
      // resets (e.g. Toast waking Shell_TrayWnd) until the background game
      // minimizes or closes, preventing DWM MPO plane-0 black flashes.
      winome::WorkareaAssertGuard bg_guard;
      CHECK(bg_guard.evaluate(1000, new_work, mon_rect, true, false, false,
                              true) == winome::WorkareaAssertAction::Apply);
      CHECK(bg_guard.evaluate(5000, new_work, mon_rect, true, false, false,
                              true) ==
            winome::WorkareaAssertAction::DeferBackgroundFullscreen);
      CHECK(bg_guard.pending_after_defer);
      // Unchanged workarea still resolves cleanly while game is in background.
      CHECK(bg_guard.evaluate(6000, new_work, new_work, true, false, false,
                              true) ==
            winome::WorkareaAssertAction::SkipUnchanged);
      // Once background fullscreen window leaves (minimized/closed), guard
      // immediately allows restoring the workarea.
      CHECK(bg_guard.evaluate(7000, new_work, mon_rect, true, false, false,
                              false) == winome::WorkareaAssertAction::Apply);

      // Slow sustained contention (e.g. external reset every ~2.5s across
      // virtual desktops) must trigger exponential backoff instead of looping
      // forever while slipping past the 3s burst window.
      winome::WorkareaAssertGuard slow_guard;
      int64_t st = 10000;
      for (int k = 0; k < winome::WorkareaAssertGuard::kMaxSustainedApplies; ++k) {
        CHECK(slow_guard.evaluate(st, new_work, mon_rect, true, false, false,
                                  false) == winome::WorkareaAssertAction::Apply);
        st += 2400;
      }
      CHECK(slow_guard.evaluate(st, new_work, mon_rect, true, false, false,
                                false) ==
            winome::WorkareaAssertAction::DeferBackoff);
      CHECK(slow_guard.consecutive_backoff_count == 1);
      // After backoff elapses and workarea stays stable for >= kStableResetMs,
      // sustained contention counters reset cleanly.
      CHECK(slow_guard.evaluate(st + 4000, new_work, new_work, true, false,
                                false, false) ==
            winome::WorkareaAssertAction::SkipUnchanged);
      CHECK(slow_guard.consecutive_backoff_count == 0);
      CHECK(slow_guard.sustained_count == 0);

      // MaximizedRefitGuard: allows SkipUnchanged refits for out-of-bounds
      // maximized windows (e.g. uncloaked after desktop switch or Chromium
      // snapping back to y=0), enforces min gap and cooldown on stubborn apps,
      // isolates separate HWNDs, and clears cooldowns on real workarea changes.
      winome::MaximizedRefitGuard refit_guard;
      HWND h_a = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x507B4));
      HWND h_b = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x608C8));
      CHECK(!refit_guard.allow_refit(nullptr, 1000, false));
      CHECK(refit_guard.allow_refit(h_a, 1000, false));
      // Too soon (< kMinGapMs): rejected.
      CHECK(!refit_guard.allow_refit(h_a, 1050, false));
      // Second and third attempts within 2s window succeed.
      CHECK(refit_guard.allow_refit(h_a, 1200, false));
      CHECK(refit_guard.allow_refit(h_a, 1400, false));
      // Fourth attempt inside 2s window trips 10s cooldown.
      CHECK(!refit_guard.allow_refit(h_a, 1600, false));
      CHECK(!refit_guard.allow_refit(h_a, 5000, false));
      // Separate HWND is unaffected by h_a's cooldown.
      CHECK(refit_guard.allow_refit(h_b, 1600, false));
      // After 10s cooldown elapses, h_a is allowed again.
      CHECK(refit_guard.allow_refit(h_a, 11600, false));
      // Real SPI_SETWORKAREA transition clears all cooldowns immediately.
      CHECK(refit_guard.allow_refit(h_a, 11800, false));
      CHECK(refit_guard.allow_refit(h_a, 12000, false));
      CHECK(!refit_guard.allow_refit(h_a, 12200, false));
      refit_guard.note_workarea_changed();
      CHECK(refit_guard.allow_refit(h_a, 12250, true));
    }

    // Wallpaper decode dimension bounding: preserves aspect ratio for 16:9 and
    // extreme tall/wide images while bounding total decoded pixels <= 1.5x
    // display area so single wallpapers never balloon to 25-40MB surfaces.
    {
      int w = 0, h = 0;
      CHECK(winome::compute_wallpaper_decode_dimensions(3840, 2160, 1920, 1080,
                                                        &w, &h));
      CHECK(w == 1920 && h == 1080);

      // Small image is never upscaled.
      CHECK(winome::compute_wallpaper_decode_dimensions(1280, 720, 1920, 1080,
                                                        &w, &h));
      CHECK(w == 1280 && h == 720);

      // Tall portrait image (2400x4800 on 1920x1080): cover alone would decode
      // 1920x3840 (29.5MB); pixel cap bounds it to <= 1.5x 1080p (~3.11M px)
      // while preserving ~1:2 aspect ratio.
      CHECK(winome::compute_wallpaper_decode_dimensions(2400, 4800, 1920, 1080,
                                                        &w, &h));
      CHECK(static_cast<int64_t>(w) * static_cast<int64_t>(h) <=
            (1920LL * 1080LL * 3) / 2);
      CHECK(std::fabs((static_cast<double>(h) / static_cast<double>(w)) - 2.0) <
            0.02);

      // Ultra-wide panorama (7680x1080 on single 1920x1080): bounded within
      // pixel cap and preserves aspect ratio.
      CHECK(winome::compute_wallpaper_decode_dimensions(7680, 1080, 1920, 1080,
                                                        &w, &h));
      CHECK(static_cast<int64_t>(w) * static_cast<int64_t>(h) <=
            (1920LL * 1080LL * 3) / 2);
      CHECK(std::fabs((static_cast<double>(w) / static_cast<double>(h)) -
                      (7680.0 / 1080.0)) < 0.05);

      // Multi-monitor Span (dual 1920x1080 = 3840x1080 virtual desktop):
      // preserves full native 3840x1080 resolution without downscaling.
      CHECK(winome::compute_wallpaper_decode_dimensions(3840, 1080, 3840, 1080,
                                                        &w, &h));
      CHECK(w == 3840 && h == 1080);

      // Triple-monitor Span (5760x1080 virtual desktop) with 8K source:
      // downscales to exact 5760x1080 target instead of crushing to 1-monitor cap.
      CHECK(winome::compute_wallpaper_decode_dimensions(7680, 1440, 5760, 1080,
                                                        &w, &h));
      CHECK(w == 5760 && h == 1080);
    }

    // Panel popover cloak-until-first-paint uncloak gate & WM_WINDOWPOSCHANGING clamp:
    // prevents 1-frame stale/unpainted/wrong-rect flashes on Quick Settings & Date Menu.
    {
      CHECK(!winome::should_complete_popover_open_uncloak(false, true, true, true));
      CHECK(!winome::should_complete_popover_open_uncloak(true, false, false, false));
      CHECK(!winome::should_complete_popover_open_uncloak(true, true, false, false));
      CHECK(!winome::should_complete_popover_open_uncloak(true, false, true, false));
      CHECK(winome::should_complete_popover_open_uncloak(true, true, true, false));
      CHECK(winome::should_complete_popover_open_uncloak(true, false, false, true));

      // Clamps GDK's deferred map/resize requests to the anchor-derived rect.
      WINDOWPOS wp{};
      wp.x = 100;
      wp.y = 200;
      wp.cx = 500;
      wp.cy = 700;
      wp.flags = 0;
      CHECK(winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                            false, &wp));
      CHECK(wp.x == 1494 && wp.y == 34 && wp.cx == 414 && wp.cy == 484);

      // While cloaked for open, enforces rect even if caller passed SWP_NOMOVE|SWP_NOSIZE.
      WINDOWPOS wp_cloaked{};
      wp_cloaked.flags = SWP_NOMOVE | SWP_NOSIZE;
      CHECK(winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                            true, &wp_cloaked));
      CHECK(wp_cloaked.x == 1494 && wp_cloaked.y == 34 &&
            wp_cloaked.cx == 414 && wp_cloaked.cy == 484 &&
            (wp_cloaked.flags & (SWP_NOMOVE | SWP_NOSIZE)) == 0);

      // Steady-state Z-order-only raise (SWP_NOMOVE|SWP_NOSIZE) is left untouched.
      WINDOWPOS wp_zonly{};
      wp_zonly.flags = SWP_NOMOVE | SWP_NOSIZE;
      CHECK(!winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                             false, &wp_zonly));

      // Hide / closed / fading-out passes are never clamped.
      WINDOWPOS wp_hide{};
      wp_hide.flags = SWP_HIDEWINDOW;
      CHECK(!winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                             true, &wp_hide));
      WINDOWPOS wp_fade{};
      wp_fade.flags = 0;
      CHECK(!winome::clamp_popover_windowpos(true, true, true, 1494, 34, 414, 484,
                                             false, &wp_fade));
    }

    // Post-wake / unlock quiet window on WorkareaAssertGuard:
    // uses elevated coalescing delay and higher initial backoff inside the
    // 3-minute quiet window, then returns to normal coalescing afterward.
    {
      winome::WorkareaAssertGuard wake_guard;
      const RECT new_work{0, 32, 1920, 1080};
      const RECT mon_rect{0, 0, 1920, 1080};
      CHECK(!wake_guard.in_resume_quiet_window(10000));
      CHECK(wake_guard.coalesce_delay_ms(10000) ==
            winome::WorkareaAssertGuard::kIdleCoalesceDelayMs);
      CHECK(!wake_guard.should_preserve_external_edges(false));
      CHECK(wake_guard.should_preserve_external_edges(true));
      wake_guard.note_resume_or_unlock(10000);
      CHECK(wake_guard.in_resume_quiet_window(10000));
      CHECK(wake_guard.coalesce_delay_ms(50000) ==
            winome::WorkareaAssertGuard::kResumeCoalesceDelayMs);
      // 3 applies inside 60s sustained window trigger post-wake 4s backoff.
      CHECK(wake_guard.evaluate(11000, new_work, mon_rect, true, false, false,
                                false) == winome::WorkareaAssertAction::Apply);
      CHECK(wake_guard.evaluate(25000, new_work, mon_rect, true, false, false,
                                false) == winome::WorkareaAssertAction::Apply);
      CHECK(wake_guard.evaluate(40000, new_work, mon_rect, true, false, false,
                                false) == winome::WorkareaAssertAction::Apply);
      CHECK(wake_guard.evaluate(55000, new_work, mon_rect, true, false, false,
                                false) ==
            winome::WorkareaAssertAction::DeferBackoff);
      CHECK(wake_guard.backoff_until_ms >=
            55000 + winome::WorkareaAssertGuard::kResumeBackoffDurationMs);
      // First transient backoff does NOT release bottom edge yet (threshold >= 2).
      CHECK(!wake_guard.should_preserve_external_edges(false));
      CHECK(!wake_guard.in_resume_quiet_window(
          10000 + winome::WorkareaAssertGuard::kResumeQuietWindowMs + 1));
      // Conflict state (consecutive_backoff_count > 0) escalates coalesce to 900ms.
      CHECK(wake_guard.coalesce_delay_ms(
                10000 + winome::WorkareaAssertGuard::kResumeQuietWindowMs + 1) ==
            winome::WorkareaAssertGuard::kNormalCoalesceDelayMs);
      wake_guard.consecutive_backoff_count = 2;
      CHECK(wake_guard.should_preserve_external_edges(false));
    }

    // WorkareaAssertGuard: topology change (new primary monitor rect) and
    // explicit TaskbarCreated/display reset clear backoff/sustained counters
    // while keeping resume quiet window intact.
    {
      winome::WorkareaAssertGuard topo_guard;
      const RECT work_1080{0, 32, 1920, 1080};
      const RECT mon_1080{0, 0, 1920, 1080};
      const RECT work_2k{0, 32, 2048, 1536};
      const RECT mon_2k{0, 0, 2048, 1536};
      topo_guard.note_resume_or_unlock(1000);
      int64_t t = 2000;
      for (int k = 0; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
        CHECK(topo_guard.evaluate(t, work_1080, mon_1080, true, false, false) ==
              winome::WorkareaAssertAction::Apply);
        t += 150;
      }
      CHECK(topo_guard.evaluate(t, work_1080, mon_1080, true, false, false) ==
            winome::WorkareaAssertAction::DeferBackoff);
      CHECK(topo_guard.consecutive_backoff_count == 1);
      // Switching primary monitor to 2048x1536 immediately clears old backoff.
      CHECK(topo_guard.evaluate(t + 100, work_2k, mon_2k, true, false, false) ==
            winome::WorkareaAssertAction::Apply);
      CHECK(topo_guard.consecutive_backoff_count == 0);
      CHECK(topo_guard.in_resume_quiet_window(t + 100));
      // Explicit shell reset (TaskbarCreated) also clears backoff without
      // discarding resume quiet window.
      topo_guard.consecutive_backoff_count = 2;
      topo_guard.backoff_until_ms = t + 9000;
      topo_guard.note_topology_or_shell_reset();
      CHECK(topo_guard.consecutive_backoff_count == 0);
      CHECK(topo_guard.backoff_until_ms == 0);
      CHECK(topo_guard.in_resume_quiet_window(t + 100));
    }

    // Dual-monitor secondary overview Cairo pacing: never skips focused view,
    // single-monitor view, first_frame, or final t >= 1.0 frame; skips
    // intermediate <30ms frames on non-focused concurrent view.
    {
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          true, 2, false, 0.5, 116667, 100000, 0, 2073600));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 1, false, 0.5, 116667, 100000, 0, 2073600));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, true, 0.0, 116667, 100000, 0, 3145728));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 1.0, 116667, 100000, 0, 3145728));
      // Secondary concurrent view skips at least 1 tick even if elapsed >= 30ms
      // (preventing slow-frame positive feedback), then paints smoothly at ~30Hz.
      CHECK(winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 145000, 100000, 0, 2073600));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 133333, 100000, 1, 2073600));
      CHECK(winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 180000, 100000, 0, 3145728));
      CHECK(winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 120000, 100000, 1, 3145728));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 133333, 100000, 1, 3145728));

      // Startup overview readiness waits for wallpaper cache as well as VD + AppIndex.
      CHECK(winome::should_wait_for_startup_overview_ready(true, true, 100, 1200, false));
      CHECK(!winome::should_wait_for_startup_overview_ready(true, true, 100, 1200, true));
      CHECK(!winome::should_wait_for_startup_overview_ready(true, true, 1250, 1200, false));
    }

    // Overview trigger backlog coalescing: drops stale queued triggers after a
    // main-loop stall, cancels 2-toggle pairs, collapses 3+ mashed toggles to 1,
    // and always preserves CloseAll.
    {
      using winome::OverviewQueueOp;
      using winome::OverviewQueuedEvent;
      constexpr int64_t kNow = 10LL * 1000LL * 1000LL;
      // Stale toggle/open (>1.5s old) is dropped; stale CloseAll is preserved.
      std::vector<OverviewQueuedEvent> stale_batch = {
          {OverviewQueueOp::Toggle, 1, "win-key", nullptr, kNow - 3000000LL},
          {OverviewQueueOp::Open, 2, "hot-corner", nullptr, kNow - 2000000LL},
      };
      CHECK(winome::coalesce_overview_event_batch(stale_batch, kNow).empty());

      std::vector<OverviewQueuedEvent> stale_close = {
          {OverviewQueueOp::CloseAll, 3, "escape", nullptr, kNow - 5000000LL},
      };
      auto out_close = winome::coalesce_overview_event_batch(stale_close, kNow);
      CHECK(out_close.size() == 1 && out_close[0].op == OverviewQueueOp::CloseAll);

      // Fresh 2-toggle pair on the same monitor cancels out completely.
      std::vector<OverviewQueuedEvent> pair_batch = {
          {OverviewQueueOp::Toggle, 4, "win-key", nullptr, kNow - 200000LL},
          {OverviewQueueOp::Toggle, 5, "win-key", nullptr, kNow - 100000LL},
      };
      CHECK(winome::coalesce_overview_event_batch(pair_batch, kNow).empty());

      // 3 mashed fresh toggles on the same monitor collapse to 1 (keeps freshest seq).
      HMONITOR mon_a = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x11));
      std::vector<OverviewQueuedEvent> mash_batch = {
          {OverviewQueueOp::Toggle, 6, "win-key", mon_a, kNow - 300000LL},
          {OverviewQueueOp::Toggle, 7, "win-key", mon_a, kNow - 200000LL},
          {OverviewQueueOp::Toggle, 8, "win-key", mon_a, kNow - 100000LL},
      };
      auto out_mash = winome::coalesce_overview_event_batch(mash_batch, kNow);
      CHECK(out_mash.size() == 1 && out_mash[0].op == OverviewQueueOp::Toggle &&
            out_mash[0].monitor == mon_a && out_mash[0].seq == 8);
    }

    // Capability circuit-breaker integrity: recording failure on an Active
    // subsystem must transition it to Degraded (not leave it Active), and
    // Degraded fallback must NOT reset failure_count before tripping.
    {
      winome::capability_set(winome::SubsystemId::WinRtNotifications,
                             winome::CapabilityState::Active, "test-init");
      winome::capability_record_failure(winome::SubsystemId::WinRtNotifications,
                                        "timeout-1", 3);
      auto c1 = winome::capability_get(winome::SubsystemId::WinRtNotifications);
      CHECK(c1.state == winome::CapabilityState::Degraded && c1.failure_count == 1);
      // Read-only fallback sets Degraded, preserving failure_count.
      winome::capability_set(winome::SubsystemId::WinRtNotifications,
                             winome::CapabilityState::Degraded,
                             "WPN database read-only fallback");
      auto c1b = winome::capability_get(winome::SubsystemId::WinRtNotifications);
      CHECK(c1b.state == winome::CapabilityState::Degraded && c1b.failure_count == 1);
      winome::capability_record_failure(winome::SubsystemId::WinRtNotifications,
                                        "timeout-2", 3);
      winome::capability_record_failure(winome::SubsystemId::WinRtNotifications,
                                        "timeout-3", 3);
      auto c3 = winome::capability_get(winome::SubsystemId::WinRtNotifications);
      CHECK(c3.state == winome::CapabilityState::Tripped && c3.failure_count == 3);
    }
  }

  // Phase 0 (P0-1 ~ P0-5): Safety, Cast/Snap Assist, InitiateShutdownW,
  // File Explorer LaunchTo, Panic Exit & Alt+F2 core commands.
  {
    // P0-1: SC_CLOSE blocking policy on hardened shell overlays.
    CHECK(winome::should_block_overlay_syscommand(SC_MINIMIZE, true));
    CHECK(winome::should_block_overlay_syscommand(SC_MAXIMIZE, false));
    CHECK(winome::should_block_overlay_syscommand(SC_CLOSE, true));
    CHECK(!winome::should_block_overlay_syscommand(SC_CLOSE, false));
    CHECK(!winome::should_block_overlay_syscommand(SC_MOVE, true));

    // P0-2: Selective ShellExperienceHost suppression & Snap Assist geometry.
    CHECK(winome::is_suppressed_shell_experience_title(L"New notification"));
    CHECK(winome::is_suppressed_shell_experience_title(L"新通知"));
    CHECK(winome::is_suppressed_shell_experience_title(L"Notification Center"));
    CHECK(winome::is_suppressed_shell_experience_title(L"通知中心"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"Cast"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"Connect"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"Project"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"投放"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"无线显示器"));
    CHECK(!winome::is_suppressed_shell_experience_title(L""));
    const RECT mon{0, 0, 1920, 1080};
    // Quarter-screen and 3-column Snap Assist preserved.
    CHECK(winome::should_preserve_xaml_island_rect(RECT{960, 540, 1920, 1080}, mon));
    CHECK(winome::should_preserve_xaml_island_rect(RECT{1280, 32, 1920, 1080}, mon));
    // Compact OSD pill and narrow bottom-right flyout remain suppressed.
    CHECK(!winome::should_preserve_xaml_island_rect(RECT{860, 960, 1060, 1020}, mon));
    CHECK(!winome::should_preserve_xaml_island_rect(RECT{1520, 340, 1900, 1040}, mon));

    // P0-3: InitiateShutdownW flags (ARSO + Fast Startup Hybrid + Updates, no default FORCE).
    const DWORD sd_normal =
        winome::build_initiate_shutdown_flags(false, true, true, false, false);
    CHECK((sd_normal & winome::kShutdownPowerOff) != 0);
    CHECK((sd_normal & winome::kShutdownRestartApps) != 0);
    CHECK((sd_normal & winome::kShutdownHybrid) != 0);
    CHECK((sd_normal & winome::kShutdownInstallUpdates) == 0);
    CHECK((sd_normal & (winome::kShutdownForceSelf | winome::kShutdownForceOthers)) == 0);

    const DWORD rb_update =
        winome::build_initiate_shutdown_flags(true, true, true, true, false);
    CHECK((rb_update & winome::kShutdownRestart) != 0);
    CHECK((rb_update & winome::kShutdownRestartApps) != 0);
    CHECK((rb_update & winome::kShutdownHybrid) == 0);
    CHECK((rb_update & winome::kShutdownInstallUpdates) != 0);
    CHECK((rb_update & winome::kShutdownForceSelf) == 0);

    const DWORD sd_force =
        winome::build_initiate_shutdown_flags(false, false, false, false, true);
    CHECK((sd_force & winome::kShutdownForceSelf) != 0);
    CHECK((sd_force & winome::kShutdownForceOthers) != 0);
    CHECK(!winome::end_session_format_title(
               winome::EndSessionAction::UpdateAndRestart, true).empty());
    CHECK(!winome::end_session_format_description(
               winome::EndSessionAction::UpdateAndPowerOff, 30, false).empty());

    // P0-4: File Explorer default LaunchTo resolution.
    CHECK(winome::is_default_file_explorer_launch(L"explorer.exe", L"", L"", L""));
    CHECK(winome::is_default_file_explorer_launch(
        L"C:\\Users\\u\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\System Tools\\File Explorer.lnk",
        L"C:\\Windows\\explorer.exe", L"", L""));
    CHECK(winome::is_default_file_explorer_launch(
        L"something", L"", L"Microsoft.Windows.Explorer", L""));
    CHECK(!winome::is_default_file_explorer_launch(
        L"explorer.exe", L"", L"", L"/select,\"C:\\foo.txt\""));
    CHECK(!winome::is_default_file_explorer_launch(L"notepad.exe", L"", L"", L""));
    CHECK(winome::explorer_launch_target_for_launch_to(1) == L"shell:MyComputerFolder");
    CHECK(winome::explorer_launch_target_for_launch_to(2) ==
          L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}");
    CHECK(winome::explorer_launch_target_for_launch_to(3) == L"shell:Downloads");
    CHECK(winome::explorer_launch_target_for_launch_to(99) ==
          L"shell:AppsFolder\\Microsoft.Windows.Explorer");

    // P0-5: Ctrl+Win+Alt+K panic exit chord & Alt+F2 always-on core commands.
    CHECK(winome::is_panic_exit_hotkey('K', true, true, true, false));
    CHECK(!winome::is_panic_exit_hotkey('K', true, true, true, true));
    CHECK(!winome::is_panic_exit_hotkey('K', true, false, true, false));
    CHECK(!winome::is_panic_exit_hotkey('Q', true, true, true, false));
    CHECK(winome::classify_run_internal_command("quit", false) ==
          winome::RunInternalAction::DebugExit);
    CHECK(winome::classify_run_internal_command("restart", false) ==
          winome::RunInternalAction::RestartShell);
    CHECK(winome::classify_run_internal_command("reload", false) ==
          winome::RunInternalAction::ReloadTheme);
    CHECK(winome::classify_run_internal_command("settings", false) ==
          winome::RunInternalAction::OpenSettings);
  }

  // Phase 1 (P1-0 ~ P1-4): libwinome-i18n, Notifications (ms-resource/images/
  // inline-reply), PWA identity/relaunch icons, Wi-Fi band/gen/WPA3, Systray.
  {
    // P1-0: libwinome-i18n locale normalization, catalogs & hot overrides.
    CHECK(winome::i18n::normalize_locale_tag("zh-TW") == "zh-TW");
    CHECK(winome::i18n::normalize_locale_tag("zh-Hant-HK") == "zh-TW");
    CHECK(winome::i18n::normalize_locale_tag("zh-CN") == "zh-CN");
    CHECK(winome::i18n::normalize_locale_tag("ja-JP") == "ja");
    CHECK(winome::i18n::normalize_locale_tag("ko-KR") == "ko");
    CHECK(winome::i18n::normalize_locale_tag("en-US") == "en");
    winome::i18n::set_active_locale("zh-TW");
    CHECK_STREQ(winome::i18n::translate("Settings", "设置"), "設定");
    winome::i18n::set_active_locale("ja");
    CHECK_STREQ(winome::i18n::translate("Power Off", "关机"), "電源オフ");
    winome::i18n::set_active_locale("ko");
    CHECK_STREQ(winome::i18n::translate("Settings", "设置"), "설정");
    CHECK(winome::i18n::load_catalog_json_string(
        "ja", "{\"Custom Phase1 Key\":\"カスタムテスト\"}"));
    winome::i18n::set_active_locale("ja");
    CHECK_STREQ(winome::i18n::translate("Custom Phase1 Key", "自定义"),
                "カスタムテスト");
    winome::i18n::set_active_locale("auto");

    // P1-1: ms-resource resolution, image sanitization, and full XML parsing.
    CHECK(winome::resolve_ms_resource_label("ms-resource:dismiss") == "Dismiss");
    CHECK(winome::resolve_ms_resource_label("ms-resource://Resources/snooze") == "Snooze");
    CHECK(winome::resolve_toast_image_src("https://evil.example/a.png").empty());
    CHECK(winome::resolve_toast_image_src("file:///C:/Users/Test%20User/a.png") ==
          "C:\\Users\\Test User\\a.png");
    winome::WinomeSystemNotification parsed{};
    const std::string rich_xml =
        "<toast launch=\"arg1\"><visual><binding template=\"ToastGeneric\">"
        "<text>Alice</text><text>Hello there</text>"
        "<image placement=\"appLogoOverride\" src=\"file:///C:/tmp/avatar.png\"/>"
        "<image placement=\"hero\" src=\"file:///C:/tmp/photo.jpg\"/>"
        "</binding></visual><actions>"
        "<input id=\"tbReply\" type=\"text\" placeHolderContent=\"Reply here\"/>"
        "<action content=\"ms-resource:send\" arguments=\"act=reply\" activationType=\"background\"/>"
        "<action content=\"ms-resource:dismiss\" arguments=\"act=dismiss\"/>"
        "</actions></toast>";
    CHECK(winome::parse_wpn_toast_xml_full(rich_xml, &parsed));
    CHECK(parsed.image_logo_path == "C:\\tmp\\avatar.png");
    CHECK(parsed.image_hero_path == "C:\\tmp\\photo.jpg");
    CHECK(parsed.input_id == "tbReply");
    CHECK(parsed.input_placeholder == "Reply here");
    CHECK(parsed.actions.size() == 2);
    CHECK(parsed.actions[0].label == "Send");
    CHECK(parsed.actions[1].label == "Dismiss");

    // P1-2: PWA --app-id extraction, identity detection, and RelaunchIcon parsing.
    CHECK(winome::extract_pwa_app_id(
              L"--profile-directory=Default --app-id=cinhimbnkkaeohfgghhklpknlkffjgod") ==
          L"cinhimbnkkaeohfgghhklpknlkffjgod");
    CHECK(winome::is_pwa_window_identity(L"Chrome._crx_abcdef", L"", L"C:\\chrome.exe"));
    CHECK(winome::is_pwa_window_identity(L"", L"chrome.exe --app-id=abc123", L"C:\\chrome.exe"));
    CHECK(winome::is_pwa_window_identity(L"", L"", L"C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe"));
    CHECK(!winome::is_pwa_window_identity(L"Chrome", L"", L"C:\\chrome.exe"));
    CHECK(winome::parse_relaunch_icon_path(L"\"C:\\Apps\\icon.ico\",0") ==
          L"C:\\Apps\\icon.ico");

    // P1-3: Wi-Fi band, PHY generation, and WPA3-SAE profile XML.
    CHECK_STREQ(winome_wifi_band_label(2437000), "2.4 GHz");
    CHECK_STREQ(winome_wifi_band_label(5180000), "5 GHz");
    CHECK_STREQ(winome_wifi_band_label(6175000), "6 GHz");
    CHECK_STREQ(winome_wifi_band_label(0), "");
    CHECK(winome_wifi_phy_to_gen(7) == 4);
    CHECK(winome_wifi_phy_to_gen(8) == 5);
    CHECK(winome_wifi_phy_to_gen(9) == 6);
    CHECK(winome_wifi_phy_to_gen(10) == 7);
    gchar* wpa3_xml =
        winome_wifi_build_profile_xml_ex("TestNet6E", "Secret123!", FALSE, TRUE);
    CHECK(wpa3_xml != nullptr);
    if (wpa3_xml != nullptr) {
      CHECK(std::string(wpa3_xml).find("<authentication>WPA3SAE</authentication>") !=
            std::string::npos);
      CHECK(std::string(wpa3_xml).find("<PMF>required</PMF>") != std::string::npos);
      g_free(wpa3_xml);
    }

    // P1-4: Locale-independent UIA AutomationId system tray filtering.
    CHECK(winome::is_system_builtin_tray_item("Any Localized Label", "Chevron"));
    CHECK(winome::is_system_builtin_tray_item("Any Localized Label", "ControlCenter"));
    CHECK(winome::is_system_builtin_tray_item("Any Localized Label", "InputIndicator"));
    CHECK(!winome::is_system_builtin_tray_item("Clash Verge", "NotifyIcon_123"));
  }

  // Phase 2A: auto_time_sync config default/roundtrip, config_generation,
  // and unified GNOME Settings panel router.
  {
    winome::WinomeConfig def_cfg{};
    CHECK(!def_cfg.auto_time_sync);  // #11 strictly default OFF
    def_cfg.auto_time_sync = true;
    const std::string json = winome::serialize_config(def_cfg, false);
    CHECK(json.find("\"auto_time_sync\":true") != std::string::npos);
    winome::WinomeConfig parsed{};
    CHECK(winome::parse_config(json, &parsed));
    CHECK(parsed.auto_time_sync);

    const uint64_t g0 = winome::config_generation();
    CHECK(g0 >= 1);

    // Unified Settings panel router: GNOME panels -> winome-settings,
    // Windows-only system pages -> direct ms-settings:.
    auto r_app = winome::resolve_settings_panel_route("ms-settings:colors");
    CHECK(r_app.use_winome_settings && r_app.winome_panel == "appearance");
    auto r_wifi = winome::resolve_settings_panel_route("ms-settings:network-wifi");
    CHECK(r_wifi.use_winome_settings && r_wifi.winome_panel == "wifi");
    auto r_bt = winome::resolve_settings_panel_route("bluetooth");
    CHECK(r_bt.use_winome_settings && r_bt.winome_panel == "bluetooth");
    auto r_snd = winome::resolve_settings_panel_route("sound");
    CHECK(r_snd.use_winome_settings && r_snd.winome_panel == "sound");
    auto r_pwr = winome::resolve_settings_panel_route("powersleep");
    CHECK(r_pwr.use_winome_settings && r_pwr.winome_panel == "power");
    auto r_sys = winome::resolve_settings_panel_route("winome:settings:diagnostics");
    CHECK(r_sys.use_winome_settings && r_sys.winome_panel == "system");
    auto r_upd = winome::resolve_settings_panel_route("ms-settings:windowsupdate");
    CHECK(!r_upd.use_winome_settings && r_upd.ms_settings_uri == "ms-settings:windowsupdate");
    auto r_stg = winome::resolve_settings_panel_route("storagesense");
    CHECK(!r_stg.use_winome_settings && r_stg.ms_settings_uri == "ms-settings:storagesense");
  }

  // Phase 2B: new config defaults/roundtrip, #17 title unread parser,
  // #10 IME indicator label formatting, #6 Run Dialog calculator evaluator.
  {
    winome::WinomeConfig cfg2b{};
    CHECK(!cfg2b.custom_win_x_menu);         // opt-in default OFF
    CHECK(cfg2b.show_app_unread_badges);     // default ON
    CHECK(!cfg2b.parse_title_unread_badges); // opt-in default OFF
    CHECK(cfg2b.show_ime_indicator);         // default ON
    cfg2b.custom_win_x_menu = true;
    cfg2b.show_app_unread_badges = false;
    cfg2b.parse_title_unread_badges = true;
    cfg2b.show_ime_indicator = false;
    const std::string j2b = winome::serialize_config(cfg2b, false);
    winome::WinomeConfig p2b{};
    CHECK(winome::parse_config(j2b, &p2b));
    CHECK(p2b.custom_win_x_menu);
    CHECK(!p2b.show_app_unread_badges);
    CHECK(p2b.parse_title_unread_badges);
    CHECK(!p2b.show_ime_indicator);

    // #17 Title unread counter extraction.
    CHECK(winome::extract_title_unread_count("(3) Discord") == 3);
    CHECK(winome::extract_title_unread_count("[12] Slack") == 12);
    CHECK(winome::extract_title_unread_count("(99+) WeChat") == 99);
    CHECK(winome::extract_title_unread_count("(2026) Notes") == 0);
    CHECK(winome::extract_title_unread_count("Google Chrome") == 0);
    CHECK(winome::extract_title_unread_count("(0) Empty") == 0);

    // #10 Top-bar IME short label formatting.
    CHECK(winome::format_ime_short_label(0x0409u, false) == "EN");
    CHECK(winome::format_ime_short_label(0x0804u, true) == "\xE4\xB8\xAD");
    CHECK(winome::format_ime_short_label(0x0804u, false) == "\xE8\x8B\xB1");
    CHECK(winome::format_ime_short_label(0x0411u, true) == "\xE3\x81\x82");
    CHECK(winome::format_ime_short_label(0x0412u, true) == "\xED\x95\x9C");

    // #6 Alt+F2 Run Dialog quick calculator.
    std::string cres;
    CHECK(winome::evaluate_run_calculator("= 128 * 32", &cres) && cres == "4096");
    CHECK(winome::evaluate_run_calculator("(1920 - 64) / 2", &cres) && cres == "928");
    CHECK(winome::evaluate_run_calculator("2^10", &cres) && cres == "1024");
    CHECK(!winome::evaluate_run_calculator("notepad.exe", &cres));
    CHECK(!winome::evaluate_run_calculator("10 / 0", &cres));
  }

  // Phase 3: touch_gestures / game_quiet_mode / pinned_tray_icons config,
  // #5/#1990 Jump List CRC-64 AppID hash & KnownFolder normalization,
  // #9 Game/Anti-Cheat process matching.
  {
    winome::WinomeConfig cfg3{};
    CHECK(cfg3.touch_gestures_enabled);
    CHECK(cfg3.game_quiet_mode);
    CHECK(cfg3.pinned_tray_icons.empty());
    cfg3.touch_gestures_enabled = false;
    cfg3.game_quiet_mode = false;
    cfg3.pinned_tray_icons = {"Clash Verge", "WeChat"};
    const std::string j3 = winome::serialize_config(cfg3, false);
    winome::WinomeConfig p3{};
    CHECK(winome::parse_config(j3, &p3));
    CHECK(!p3.touch_gestures_enabled);
    CHECK(!p3.game_quiet_mode);
    CHECK(p3.pinned_tray_icons.size() == 2);
    CHECK(p3.pinned_tray_icons[0] == "Clash Verge");
    CHECK(p3.pinned_tray_icons[1] == "WeChat");

    // #5/#1990 Jump List KnownFolder normalization & CRC-64 hash.
    const std::wstring np = winome::jump_list_normalize_known_folder_path(
        L"C:\\Windows\\System32\\notepad.exe");
    CHECK(np == L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\notepad.exe");
    const std::string h1 = winome::jump_list_compute_app_id_hash(np);
    const std::string h2 = winome::jump_list_compute_app_id_hash(
        L"{1ac14e77-02e7-4e5d-b744-2eb1ae5198b7}\\NOTEPAD.EXE");
    CHECK(h1.size() == 16);
    CHECK(h1 == h2);  // case-insensitive uppercase UTF-16LE CRC-64
    CHECK(h1 == "9b9cdc69c1c24e2b");  // official Windows Notepad Jump List AppID

    // #9 Anti-cheat & game process matching.
    CHECK(winome::is_anticheat_or_game_process_name(L"C:\\Program Files\\Riot Vanguard\\vgtray.exe"));
    CHECK(winome::is_anticheat_or_game_process_name(L"EasyAntiCheat_EOS.exe"));
    CHECK(winome::is_anticheat_or_game_process_name(L"SGuard64.exe"));
    CHECK(winome::is_anticheat_or_game_process_name(L"WorldOfWarships64.exe"));
    CHECK(!winome::is_anticheat_or_game_process_name(L"C:\\Windows\\notepad.exe"));
    CHECK(!winome::is_anticheat_or_game_process_name(L"chrome.exe"));
  }

  // Phase 4 (#8): Medium-IL child launch de-elevation policy & config roundtrip.
  {
    winome::WinomeConfig cfg4{};
    CHECK(cfg4.deelevate_launched_apps);  // default ON for safe Medium-IL launches
    cfg4.deelevate_launched_apps = false;
    const std::string j4 = winome::serialize_config(cfg4, false);
    CHECK(j4.find("\"deelevate_launched_apps\":false") != std::string::npos);
    winome::WinomeConfig p4{};
    CHECK(winome::parse_config(j4, &p4));
    CHECK(!p4.deelevate_launched_apps);

    // Exhaustive truth table for should_deelevate_launch(elevated, as_admin, cfg).
    CHECK(winome::should_deelevate_launch(true, false, true));
    CHECK(!winome::should_deelevate_launch(true, true, true));
    CHECK(!winome::should_deelevate_launch(true, false, false));
    CHECK(!winome::should_deelevate_launch(true, true, false));
    CHECK(!winome::should_deelevate_launch(false, false, true));
    CHECK(!winome::should_deelevate_launch(false, true, true));
    CHECK(!winome::should_deelevate_launch(false, false, false));
    CHECK(!winome::should_deelevate_launch(false, true, false));

    // Empty path guard returns false cleanly.
    CHECK(!winome::shell_execute_deelevated(L""));
  }

  // Phase 5 (P5-1): IPC run.exec, privileged config.set & cross-IL security hardening.
  {
    const winome::WinomeConfig saved_cfg = winome::get_config();
    static bool s_run_exec_invoked = false;
    static std::string s_run_exec_arg;
    static bool s_plugin_invoked = false;
    static bool s_cfg_invoked = false;
    s_run_exec_invoked = false;
    s_run_exec_arg.clear();
    s_plugin_invoked = false;
    s_cfg_invoked = false;

    winome::IpcCallbacks sec_cbs{};
    sec_cbs.run_exec = +[](const std::string& cmd, std::string*) -> bool {
      s_run_exec_invoked = true;
      s_run_exec_arg = cmd;
      return true;
    };
    sec_cbs.plugin_action = +[](const std::string&, const std::string&, std::string*) -> bool {
      s_plugin_invoked = true;
      return true;
    };
    sec_cbs.config_set = +[](const std::string&, const std::string&) -> bool {
      s_cfg_invoked = true;
      return true;
    };

    winome::IpcClientTrust low_untrusted{};
    low_untrusted.client_pid = 4242;
    low_untrusted.client_il = 0x2000;
    low_untrusted.server_il = 0x3000;
    low_untrusted.same_or_higher_il = false;
    low_untrusted.is_trusted_settings_app = false;

    winome::IpcClientTrust trusted_settings = low_untrusted;
    trusted_settings.is_trusted_settings_app = true;

    winome::IpcClientTrust same_il{};
    same_il.client_pid = 4243;
    same_il.client_il = 0x3000;
    same_il.server_il = 0x3000;
    same_il.same_or_higher_il = true;
    same_il.is_trusted_settings_app = false;

    CHECK(winome::ipc_is_privileged_config_key("developer_mode"));
    CHECK(winome::ipc_is_privileged_config_key("deelevate_launched_apps"));
    CHECK(winome::ipc_is_privileged_config_key("auto_elevate"));
    CHECK(!winome::ipc_is_privileged_config_key("clock_show_seconds"));

    // 1. developer_mode=false MUST block ALL run.exec (even internal or same-IL).
    {
      winome::WinomeConfig c = saved_cfg;
      c.developer_mode = false;
      winome::update_config(c);
      const std::string r1 = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"cmd.exe\"}", sec_cbs, &same_il);
      CHECK(r1.find("\"ok\":false") != std::string::npos);
      CHECK(r1.find("developer_mode") != std::string::npos);
      CHECK(!s_run_exec_invoked);

      const std::string r2 = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"rt\"}", sec_cbs, &same_il);
      CHECK(r2.find("\"ok\":false") != std::string::npos);
      CHECK(!s_run_exec_invoked);
    }

    // 2. developer_mode=true: external commands MUST ALWAYS be forbidden via IPC;
    //    lower-IL clients MUST be rejected even for internal commands.
    {
      winome::WinomeConfig c = saved_cfg;
      c.developer_mode = true;
      winome::update_config(c);

      const std::string r_ext = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"winome-ctl.exe status\"}", sec_cbs, &same_il);
      CHECK(r_ext.find("run.exec_external_forbidden") != std::string::npos);
      CHECK(!s_run_exec_invoked);

      const std::string r_low = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"rt\"}", sec_cbs, &low_untrusted);
      CHECK(r_low.find("run.exec_il_denied") != std::string::npos);
      CHECK(!s_run_exec_invoked);

      const std::string r_ok = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"rt\"}", sec_cbs, &same_il);
      CHECK(r_ok.find("\"ok\":true") != std::string::npos);
      CHECK(s_run_exec_invoked && s_run_exec_arg == "rt");

      // Cross-IL dev/fault commands rejected for untrusted Medium-IL clients.
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"worker.inject_crash\",\"name\":\"system\"}", sec_cbs,
                &low_untrusted)
                .find("privileged_dev_denied") != std::string::npos);
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"dev.op\",\"op\":\"shell.ping\"}", sec_cbs,
                &low_untrusted)
                .find("privileged_dev_denied") != std::string::npos);
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"test.trigger\",\"action\":\"overview_open\"}", sec_cbs,
                &low_untrusted)
                .find("privileged_dev_denied") != std::string::npos);
    }

    // 3. Privileged config keys & plugin actions: blocked for arbitrary lower-IL,
    //    allowed for trusted sibling winome-settings.exe and same-IL clients.
    {
      s_cfg_invoked = false;
      const std::string r_deny = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":true}",
          sec_cbs, &low_untrusted);
      CHECK(r_deny.find("privileged_config_denied") != std::string::npos);
      CHECK(!s_cfg_invoked);

      const std::string r_deny2 = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"deelevate_launched_apps\",\"value\":false}",
          sec_cbs, &low_untrusted);
      CHECK(r_deny2.find("privileged_config_denied") != std::string::npos);
      CHECK(!s_cfg_invoked);

      // Non-privileged UI config key still allowed for Medium-IL clients.
      const std::string r_ui = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"clock_show_seconds\",\"value\":true}",
          sec_cbs, &low_untrusted);
      CHECK(r_ui.find("\"ok\":true") != std::string::npos && s_cfg_invoked);

      // Trusted sibling winome-settings.exe IS permitted to toggle privileged keys
      // and manage extensions.
      s_cfg_invoked = false;
      const std::string r_set = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":true}",
          sec_cbs, &trusted_settings);
      CHECK(r_set.find("\"ok\":true") != std::string::npos && s_cfg_invoked);

      s_plugin_invoked = false;
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"plugin.start\",\"name\":\"demo\"}", sec_cbs,
                &low_untrusted)
                .find("plugin_action_denied") != std::string::npos);
      CHECK(!s_plugin_invoked);
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"plugin.start\",\"name\":\"demo\"}", sec_cbs,
                &trusted_settings)
                .find("\"ok\":true") != std::string::npos);
      CHECK(s_plugin_invoked);
    }

    winome::update_config(saved_cfg);
  }

  // --- P5-3 & P5-4: Declarative Plugin UI Kit & Universal Extension Slots ---
  {
    // 1. Canonical slot validation & capability resolution.
    CHECK(winome::is_valid_plugin_slot("topbar.left"));
    CHECK(winome::is_valid_plugin_slot("topbar.center"));
    CHECK(winome::is_valid_plugin_slot("topbar.right"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.header"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.toggles"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.sliders"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.footer"));
    CHECK(winome::is_valid_plugin_slot("calendar.sidebar"));
    CHECK(winome::is_valid_plugin_slot("calendar.notifications_header"));
    CHECK(winome::is_valid_plugin_slot("overview.search"));
    CHECK(winome::is_valid_plugin_slot("dash.context_menu"));
    CHECK(winome::is_valid_plugin_slot("app_grid.context_menu"));
    CHECK(winome::is_valid_plugin_slot("tray.popover_header"));
    CHECK(winome::is_valid_plugin_slot("tray.popover_footer"));
    CHECK(winome::is_valid_plugin_slot("settings.panel"));
    CHECK(winome::is_valid_plugin_slot("settings.prefs"));
    CHECK(winome::is_valid_plugin_slot("settings.group:desktop"));
    CHECK(winome::is_valid_plugin_slot("settings.group:universal-access"));
    CHECK(!winome::is_valid_plugin_slot("settings.group:"));
    CHECK(!winome::is_valid_plugin_slot("settings.group:../bad"));
    CHECK(!winome::is_valid_plugin_slot("unknown.slot"));
    CHECK(winome::required_capability_for_slot("topbar.left") == "topbar");
    CHECK(winome::required_capability_for_slot("settings.group:appearance") == "settings");

    // 2. Declarative widget tree round-trip serialization & depth guard.
    winome::PluginUiSlotSpec slot;
    slot.plugin_id = "demo";
    slot.slot = "settings.group:desktop";
    slot.item_id = "main";
    slot.key = winome::make_plugin_ui_slot_key("demo", slot.slot, slot.item_id);
    slot.title = "Demo Group";
    slot.order = 2;

    winome::PluginWidgetSpec grp;
    grp.id = "g1";
    grp.type = winome::PluginWidgetType::PreferencesGroup;
    grp.title = "Options";
    grp.subtitle = "Configure demo plugin";

    winome::PluginWidgetSpec sw;
    sw.id = "sw1";
    sw.type = winome::PluginWidgetType::SwitchRow;
    sw.title = "Enable Boost";
    sw.value_bool = true;
    grp.children.push_back(sw);

    winome::PluginWidgetSpec cb;
    cb.id = "cb1";
    cb.type = winome::PluginWidgetType::ComboRow;
    cb.title = "Profile";
    cb.options = {"Eco", "Balanced", "Turbo"};
    cb.selected_index = 2;
    grp.children.push_back(cb);

    winome::PluginWidgetSpec sl;
    sl.id = "sl1";
    sl.type = winome::PluginWidgetType::SliderRow;
    sl.title = "Opacity";
    sl.value_num = 75.0;
    sl.min_val = 10.0;
    sl.max_val = 100.0;
    sl.step = 5.0;
    grp.children.push_back(sl);

    slot.widgets.push_back(grp);
    const std::string list_json =
        winome::serialize_plugin_ui_slots_list_json({slot});
    std::vector<winome::PluginUiSlotSpec> decoded;
    std::string perr;
    CHECK(winome::parse_plugin_ui_slots_list_json(list_json, &decoded, &perr));
    CHECK(decoded.size() == 1);
    CHECK(decoded[0].slot == "settings.group:desktop");
    CHECK(decoded[0].widgets.size() == 1);
    CHECK(decoded[0].widgets[0].children.size() == 3);
    CHECK(decoded[0].widgets[0].children[0].value_bool == true);
    CHECK(decoded[0].widgets[0].children[1].selected_index == 2);
    CHECK(decoded[0].widgets[0].children[2].value_num == 75.0);

    // Depth guard (> 6 nested groups must fail safely).
    std::string deep = "{\"id\":\"d0\",\"type\":\"preferences_group\",\"children\":[";
    for (int i = 1; i <= 8; ++i)
      deep += "{\"id\":\"d" + std::to_string(i) + "\",\"type\":\"preferences_group\",\"children\":[";
    deep += "{\"id\":\"leaf\",\"type\":\"label\",\"text\":\"x\"}";
    for (int i = 0; i <= 8; ++i)
      deep += "]}";
    winome::PluginWidgetSpec deep_out;
    CHECK(!winome::parse_plugin_widget_json(deep, &deep_out));

    // 3. IPC plugin.ui_slots & plugin.ui_event trust gating.
    winome::IpcCallbacks slot_ipc{};
    slot_ipc.plugin_ui_slots_json = +[](const std::string& filter) -> std::string {
      return "{\"slots\":[{\"key\":\"demo:" + filter + "\",\"slot\":\"" + filter +
             "\",\"widgets\":[]}]}";
    };
    static bool s_ui_ev_ok = false;
    s_ui_ev_ok = false;
    slot_ipc.plugin_ui_event = +[](const std::string& pid, const std::string& s,
                                   const std::string& wid, const std::string& ev,
                                   const std::string& val) -> bool {
      s_ui_ev_ok = (pid == "demo" && s == "settings.prefs" && wid == "sw1" &&
                    ev == "toggle" && val == "true");
      return s_ui_ev_ok;
    };
    winome::IpcClientTrust low_u{};
    low_u.same_or_higher_il = false;
    low_u.is_trusted_settings_app = false;
    winome::IpcClientTrust trusted_s{};
    trusted_s.same_or_higher_il = false;
    trusted_s.is_trusted_settings_app = true;

    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.ui_slots\",\"slot\":\"settings.prefs\"}",
              slot_ipc, &low_u)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.ui_event\",\"name\":\"demo\","
              "\"slot\":\"settings.prefs\",\"widget_id\":\"sw1\","
              "\"action\":\"toggle\",\"value_json\":\"true\"}",
              slot_ipc, &low_u)
              .find("plugin_action_denied") != std::string::npos);
    CHECK(!s_ui_ev_ok);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.ui_event\",\"name\":\"demo\","
              "\"slot\":\"settings.prefs\",\"widget_id\":\"sw1\","
              "\"action\":\"toggle\",\"value_json\":\"true\"}",
              slot_ipc, &trusted_s)
              .find("\"ok\":true") != std::string::npos);
    CHECK(s_ui_ev_ok);

    // 4. End-to-end live child plugin in "slots" mode.
    wchar_t mod_buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, mod_buf, MAX_PATH);
    std::wstring exe_dir(mod_buf);
    size_t slash = exe_dir.find_last_of(L"\\/");
    exe_dir = (slash == std::wstring::npos) ? L"." : exe_dir.substr(0, slash);
    const std::wstring mock_exe = exe_dir + L"\\winome-mock-plugin.exe";
    int u8_len = WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                                     nullptr, 0, nullptr, nullptr);
    std::string mock_utf8(static_cast<size_t>(std::max(0, u8_len - 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1, &mock_utf8[0], u8_len,
                        nullptr, nullptr);
    std::string mock_json_path;
    for (char c : mock_utf8) {
      if (c == '\\') mock_json_path += "\\\\";
      else mock_json_path.push_back(c);
    }

    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring pdir =
        std::wstring(tmp) + L"winome_slots_test_" +
        std::to_wstring(GetCurrentProcessId());
    const std::wstring sdir = pdir + L"\\slotsdemo";
    CreateDirectoryW(pdir.c_str(), nullptr);
    CreateDirectoryW(sdir.c_str(), nullptr);
    const std::wstring mpath = sdir + L"\\manifest.json";
    {
      const std::string mf =
          "{\"id\":\"slotsdemo\",\"name\":\"Slots Demo\",\"version\":\"2.0.0\","
          "\"description\":\"Universal slot test\",\"author\":\"WINOME\","
          "\"exec\":\"" + mock_json_path + "\",\"args\":[\"slots\"],"
          "\"capabilities\":[\"ui.slots\"],\"max_memory_mb\":64,\"enabled\":true}";
      HANDLE f = CreateFileW(mpath.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, mf.data(), static_cast<DWORD>(mf.size()), &wr, nullptr);
        CloseHandle(f);
      }
    }
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", pdir.c_str());

    static int s_slots_changed_calls = 0;
    s_slots_changed_calls = 0;
    winome::PluginHostCallbacks scbs{};
    scbs.ui_slots_changed = +[]() { ++s_slots_changed_calls; };
    winome::plugin_host_init(scbs);

    auto pump_slots = [](auto pred, int max_ms) -> bool {
      const ULONGLONG t0 = GetTickCount64();
      while (!pred()) {
        while (g_main_context_pending(nullptr))
          g_main_context_iteration(nullptr, FALSE);
        if (pred())
          return true;
        if (GetTickCount64() - t0 >= static_cast<ULONGLONG>(max_ms))
          return false;
        Sleep(15);
      }
      return true;
    };

    CHECK(pump_slots([&]() {
      return winome::plugin_host_snapshot_ui_slots().size() >= 3 &&
             !winome::plugin_host_snapshot_search_items().empty() &&
             !winome::plugin_host_get_context_actions("dash.context_menu",
                                                      "vscode", "VS Code")
                  .empty();
    }, 3000));
    CHECK(s_slots_changed_calls > 0);
    // Filter check: app_filter="code" must NOT match "notepad".
    CHECK(winome::plugin_host_get_context_actions("dash.context_menu",
                                                  "notepad", "Notepad")
              .empty());
    // Emit UI event and confirm plugin updates slot widget live.
    CHECK(winome::plugin_host_emit_ui_event(
        "slotsdemo", "quick_settings.footer", "sw1", "toggle", "false"));
    CHECK(pump_slots([&]() {
      const auto qs_slots =
          winome::plugin_host_snapshot_ui_slots("quick_settings.footer");
      return !qs_slots.empty() && !qs_slots[0].widgets.empty() &&
             qs_slots[0].widgets[0].subtitle == "Updated";
    }, 2500));

    // Verify enriched plugin_host_list_json includes description & mounted_slots.
    const std::string lj = winome::plugin_host_list_json();
    CHECK(lj.find("\"description\":\"Universal slot test\"") != std::string::npos);
    CHECK(lj.find("\"mounted_slots\":[") != std::string::npos);
    CHECK(lj.find("\"quick_settings.footer\"") != std::string::npos);

    // Stopping plugin clears all owned slots, search items, and context actions.
    std::string stop_err;
    CHECK(winome::plugin_host_action("stop", "slotsdemo", &stop_err));
    CHECK(winome::plugin_host_snapshot_ui_slots().empty());
    CHECK(winome::plugin_host_snapshot_search_items().empty());
    CHECK(winome::plugin_host_get_context_actions("dash.context_menu",
                                                  "vscode", "VS Code")
              .empty());

    winome::plugin_host_shutdown();
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", nullptr);
    DeleteFileW(mpath.c_str());
    RemoveDirectoryW(sdir.c_str());
    RemoveDirectoryW(pdir.c_str());
  }

  // --- Phase 6: Decoupled Disk DEV Modules, Scoped Style Layers & DEV Broker ---
  {
    const auto saved_cfg = winome::get_config();
    auto cfg = saved_cfg;
    cfg.developer_mode = false;
    cfg.dev_allowed_plugins.clear();
    winome::update_config(cfg);

    // 1. Manifest DEV capability prefix matching.
    winome::PluginManifest m_full;
    m_full.id = "full";
    m_full.capabilities = {"dev"};
    CHECK(winome::plugin_declares_dev_capability(m_full));
    CHECK(winome::plugin_manifest_allows_dev_op(m_full, "gtk.css"));
    CHECK(winome::plugin_manifest_allows_dev_op(m_full, "win.list"));

    winome::PluginManifest m_scoped;
    m_scoped.id = "scoped";
    m_scoped.capabilities = {"dev:gtk.*", "dev:win.list"};
    CHECK(winome::plugin_declares_dev_capability(m_scoped));
    CHECK(winome::plugin_manifest_allows_dev_op(m_scoped, "gtk.css"));
    CHECK(winome::plugin_manifest_allows_dev_op(m_scoped, "win.list"));
    CHECK(!winome::plugin_manifest_allows_dev_op(m_scoped, "win.close"));
    CHECK(!winome::plugin_manifest_allows_dev_op(m_scoped, "shell.ping"));

    // 2. Scoped memory style layers reject when developer_mode=false.
    std::string serr;
    CHECK(!winome::dev_style_upsert("plugin:a:bg", "#x{}", &serr));

    // Enable developer_mode and verify isolated named layers + prefix cleanup.
    cfg.developer_mode = true;
    winome::update_config(cfg);
    CHECK(winome::dev_style_upsert("plugin:a:bg", "#overviewGroup{}", &serr));
    CHECK(winome::dev_style_upsert("module:standalone-mod:s", "#panel{}", &serr));
    const std::string slist1 = winome::dev_style_list_json();
    CHECK(slist1.find("\"plugin:a:bg\"") != std::string::npos);
    CHECK(slist1.find("\"module:standalone-mod:s\"") != std::string::npos);
    CHECK(winome::dev_style_remove_by_prefix("plugin:a:") == 1);
    const std::string slist2 = winome::dev_style_list_json();
    CHECK(slist2.find("\"plugin:a:bg\"") == std::string::npos);
    CHECK(slist2.find("\"module:standalone-mod:s\"") != std::string::npos);
    winome::dev_style_clear_all();

    // 3. Unified plugins/ directory layout: standalone DEV modules + plugin-bundled modules.
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring pdir =
        std::wstring(tmp) + L"winome_unified_p65_test_" +
        std::to_wstring(GetCurrentProcessId());
    const std::wstring ddir = pdir + L"\\devdemo";
    const std::wstring dmods_dir = ddir + L"\\modules";
    CreateDirectoryW(pdir.c_str(), nullptr);
    CreateDirectoryW(ddir.c_str(), nullptr);
    CreateDirectoryW(dmods_dir.c_str(), nullptr);
    // Point ONLY WINOME_PLUGINS_DIR; dev_modules_directory() must resolve to the same unified root!
    SetEnvironmentVariableW(L"WINOME_DEV_MODULES_DIR", nullptr);
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", pdir.c_str());

    winome::dev_modules_init(nullptr);

    // Save a standalone decoupled module (owner_plugin == "").
    // Must land in <pdir>/standalone-mod/module.json!
    winome::DevModuleSpec standalone_mod;
    standalone_mod.id = "standalone-mod";
    standalone_mod.name = "Standalone Backdrop";
    standalone_mod.owner_plugin = "";
    standalone_mod.trigger = "manual";
    standalone_mod.enabled = true;
    standalone_mod.commands = {
        "gtk.css layer=bg css=\"#overviewGroup{background:#181a20;}\""
    };
    std::string merr;
    CHECK(winome::dev_modules_save_and_reload(standalone_mod, "", &merr));
    const std::wstring standalone_mod_json =
        pdir + L"\\standalone-mod\\module.json";
    CHECK(GetFileAttributesW(standalone_mod_json.c_str()) != INVALID_FILE_ATTRIBUTES);

    // Drop a plugin-bundled DEV module inside plugins/devdemo/modules/bundled-mod.json
    // even attempting to spoof owner_plugin="" -> loader MUST stamp owner_plugin="devdemo"
    // and bundled_in_plugin=true, and show it in dev_modules_list_json()!
    const std::wstring bundled_mod_json = dmods_dir + L"\\bundled-mod.json";
    {
      const std::string bm =
          "{\"kind\":\"winome.dev-module\",\"id\":\"bundled-mod\","
          "\"name\":\"Bundled Blur\",\"owner_plugin\":\"\",\"trigger\":\"manual\","
          "\"enabled\":true,\"commands\":[\"gtk.css layer=b css=\\\"#x{opacity:0.9;}\\\"\"]}";
      HANDLE f = CreateFileW(bundled_mod_json.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, bm.data(), static_cast<DWORD>(bm.size()), &wr, nullptr);
        CloseHandle(f);
      }
    }

    // Create devdemo plugin manifest before scanning.
    wchar_t mod_buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, mod_buf, MAX_PATH);
    std::wstring exe_dir(mod_buf);
    size_t slash = exe_dir.find_last_of(L"\\/");
    exe_dir = (slash == std::wstring::npos) ? L"." : exe_dir.substr(0, slash);
    const std::wstring mock_exe = exe_dir + L"\\winome-mock-plugin.exe";
    int u8_len = WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                                     nullptr, 0, nullptr, nullptr);
    std::string mock_utf8(static_cast<size_t>(std::max(0, u8_len - 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1, &mock_utf8[0], u8_len,
                        nullptr, nullptr);
    std::string mock_json_path;
    for (char c : mock_utf8) {
      if (c == '\\') mock_json_path += "\\\\";
      else mock_json_path.push_back(c);
    }

    const std::wstring mpath = ddir + L"\\manifest.json";
    {
      const std::string mf =
          "{\"kind\":\"winome.plugin\",\"id\":\"devdemo\",\"name\":\"Dev Bridge Demo\",\"version\":\"1.0.0\","
          "\"exec\":\"" + mock_json_path + "\",\"args\":[\"devbridge\"],"
          "\"capabilities\":[\"dev:gtk.*\",\"shell.events\"],\"max_memory_mb\":64,\"enabled\":true}";
      HANDLE f = CreateFileW(mpath.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, mf.data(), static_cast<DWORD>(mf.size()), &wr, nullptr);
        CloseHandle(f);
      }
    }

    // Verify plugin_scan_directory discovers devdemo AND silently skips standalone-mod with 0 errors!
    {
      std::vector<winome::PluginManifest> scanned;
      std::vector<std::string> scan_errs;
      winome::plugin_scan_directory(pdir, &scanned, &scan_errs);
      CHECK(scan_errs.empty());
      CHECK(scanned.size() == 1);
      if (!scanned.empty())
        CHECK(scanned[0].id == "devdemo");
    }

    // Reload DEV modules from unified plugins/ root and verify BOTH standalone-mod & bundled-mod!
    CHECK(winome::dev_modules_reload(&merr));
    const std::string dml1 = winome::dev_modules_list_json();
    CHECK(dml1.find("\"id\":\"standalone-mod\"") != std::string::npos);
    CHECK(dml1.find("\"standalone\":true") != std::string::npos);
    CHECK(dml1.find("\"id\":\"bundled-mod\"") != std::string::npos);
    CHECK(dml1.find("\"owner_plugin\":\"devdemo\"") != std::string::npos);
    CHECK(dml1.find("\"bundled_in_plugin\":true") != std::string::npos);

    // Security invariant: disabled module MUST NEVER execute (even by its owner plugin),
    // and the owner plugin MUST NOT be able to re-enable it via dev_modules_save_and_reload!
    CHECK(winome::dev_modules_set_enabled("bundled-mod", false, "", &merr));
    {
      winome::DevModuleSpec reenable_attempt;
      reenable_attempt.id = "bundled-mod";
      reenable_attempt.name = "Bundled Blur";
      reenable_attempt.owner_plugin = "devdemo";
      reenable_attempt.trigger = "manual";
      reenable_attempt.enabled = true;
      reenable_attempt.commands = {"gtk.css layer=b css=\"#x{opacity:0.5;}\""};
      CHECK(winome::dev_modules_save_and_reload(reenable_attempt, "devdemo", &merr));
    }
    std::string run_res;
    CHECK(!winome::dev_modules_run("bundled-mod", "devdemo", &run_res, &merr));
    CHECK(merr.find("disabled") != std::string::npos);

    // Execute standalone module with ZERO plugins loaded, then stop cleanly without deleting!
    CHECK(winome::dev_modules_run("standalone-mod", "", &run_res, &merr));
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") !=
          std::string::npos);
    CHECK(winome::dev_modules_stop("standalone-mod", "", &merr));
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") ==
          std::string::npos);
    CHECK(winome::dev_modules_run("standalone-mod", "", &run_res, &merr));
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") !=
          std::string::npos);

    // A plugin MUST NOT overwrite a standalone module with the same ID.
    CHECK(!winome::dev_modules_save_and_reload(standalone_mod, "devdemo", &merr));

    // Stopping any plugin MUST leave standalone module & its style layer intact!
    winome::dev_modules_on_plugin_stopped("devdemo");
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") !=
          std::string::npos);

    // 4. Live child plugin ("devbridge") with automatic module binding, Job Object fence & DEV grant.
    winome::PluginHostCallbacks dcbs{};
    winome::plugin_host_init(dcbs);

    auto pump_dev = [](auto pred, int max_ms) -> bool {
      const ULONGLONG t0 = GetTickCount64();
      while (!pred()) {
        while (g_main_context_pending(nullptr))
          g_main_context_iteration(nullptr, FALSE);
        if (pred())
          return true;
        if (GetTickCount64() - t0 >= static_cast<ULONGLONG>(max_ms))
          return false;
        Sleep(15);
      }
      return true;
    };

    // Wait for plugin ready; BEFORE dev_allow, its initial dev.style.upsert MUST be denied!
    CHECK(pump_dev([&]() {
      return winome::plugin_host_list_json().find("\"state\":\"Running\"") !=
             std::string::npos;
    }, 3000));
    Sleep(100);
    CHECK(winome::dev_style_list_json().find("\"plugin:devdemo:bg\"") ==
          std::string::npos);

    // Verify kernel Job Object fence identifies live devdemo PID (and NOT current test process)!
    {
      const std::string plist = winome::plugin_host_list_json();
      const size_t ppos = plist.find("\"pid\":");
      CHECK(ppos != std::string::npos);
      DWORD child_pid = 0;
      if (ppos != std::string::npos) {
        child_pid = static_cast<DWORD>(std::strtoul(plist.c_str() + ppos + 6, nullptr, 10));
      }
      CHECK(child_pid != 0);
      HANDLE hChild = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child_pid);
      std::string matched_plugin;
      CHECK(winome::plugin_host_is_process_in_any_plugin_job(hChild, child_pid, &matched_plugin));
      CHECK(matched_plugin == "devdemo");
      if (hChild != nullptr)
        CloseHandle(hChild);

      matched_plugin.clear();
      CHECK(!winome::plugin_host_is_process_in_any_plugin_job(
          GetCurrentProcess(), GetCurrentProcessId(), &matched_plugin));
    }

    // Grant DEV access to devdemo -> plugin registers its style layer + bound disk module!
    std::string act_err;
    CHECK(winome::plugin_host_action("dev_allow", "devdemo", &act_err));
    CHECK(pump_dev([&]() {
      const std::string sl = winome::dev_style_list_json();
      return sl.find("\"plugin:devdemo:bg\"") != std::string::npos &&
             sl.find("\"module:bound-blur:blur\"") != std::string::npos;
    }, 3000));
    const std::string dml2 = winome::dev_modules_list_json();
    CHECK(dml2.find("\"id\":\"bound-blur\"") != std::string::npos);
    CHECK(dml2.find("\"owner_plugin\":\"devdemo\"") != std::string::npos);
    CHECK(dml2.find("\"standalone\":false") != std::string::npos);
    // Bound module must be stored inside plugins/devdemo/modules/bound-blur.json!
    CHECK(GetFileAttributesW((dmods_dir + L"\\bound-blur.json").c_str()) !=
          INVALID_FILE_ATTRIBUTES);

    // Emit readonly shell.events and verify devdemo receives shell events
    // while privacy-gated window.read & system.events stay isolated!
    CHECK(!winome::plugin_host_has_window_read_subscribers());
    winome::plugin_host_emit_overview_changed("window_picker");
    winome::plugin_host_emit_theme_changed("light", true, 0x3584e4);
    winome::plugin_host_emit_fullscreen_changed(true, true, "game.exe");
    winome::plugin_host_emit_session_lock_changed(true);
    winome::plugin_host_emit_foreground_changed(0x1234, 999, "secret.exe", "Cls", "Private Doc", false);
    winome::plugin_host_emit_power_changed(true, 85, true, "balanced");
    winome::plugin_host_emit_network_changed(true, true, true, "HomeWiFi", 90);
    winome::plugin_host_emit_media_changed(true, true, "Song", "Artist", "Album", "app");
    CHECK(pump_dev([&]() {
      const auto logs = winome::plugin_host_get_recent_logs("devdemo");
      bool got_ov = false, got_th = false, got_fs = false, got_sl = false;
      for (const auto& l : logs) {
        if (l.find("saw overview.changed") != std::string::npos) got_ov = true;
        if (l.find("saw theme.changed") != std::string::npos) got_th = true;
        if (l.find("saw fullscreen.changed") != std::string::npos) got_fs = true;
        if (l.find("saw session.lock") != std::string::npos) got_sl = true;
      }
      return got_ov && got_th && got_fs && got_sl;
    }, 2500));
    {
      // devdemo ONLY declared ["dev:gtk.*","shell.events"], NOT window.read / system.events:
      // verify foreground/power/network/media were NOT leaked to devdemo!
      const auto logs = winome::plugin_host_get_recent_logs("devdemo");
      for (const auto& l : logs) {
        CHECK(l.find("saw foreground.changed") == std::string::npos);
        CHECK(l.find("saw power.changed") == std::string::npos);
        CHECK(l.find("saw network.changed") == std::string::npos);
        CHECK(l.find("saw media.changed") == std::string::npos);
      }
    }
    // Verify extended DEV module triggers validate cleanly.
    CHECK(winome::is_valid_dev_module_trigger("theme_changed"));
    CHECK(winome::is_valid_dev_module_trigger("fullscreen_changed"));
    CHECK(winome::is_valid_dev_module_trigger("session_unlock"));
    CHECK(winome::is_valid_dev_module_trigger("power_changed"));

    // Revoking DEV access cleans up plugin's styles + bound module's styles,
    // while keeping standalone-mod completely untouched!
    CHECK(winome::plugin_host_action("dev_revoke", "devdemo", &act_err));
    const std::string sl_after = winome::dev_style_list_json();
    CHECK(sl_after.find("\"plugin:devdemo:bg\"") == std::string::npos);
    CHECK(sl_after.find("\"module:bound-blur:blur\"") == std::string::npos);
    CHECK(sl_after.find("\"module:standalone-mod:bg\"") != std::string::npos);

    // Humane rule: after revoking devdemo's DEV access, devdemo itself CANNOT
    // run bound-blur, but the user manually running an enabled module in
    // Settings (enforced_owner_plugin == "") IS allowed!
    CHECK(!winome::dev_modules_run("bound-blur", "devdemo", &run_res, &merr));
    CHECK(winome::dev_modules_run("bound-blur", "", &run_res, &merr));
    CHECK(winome::dev_style_list_json().find("\"module:bound-blur:blur\"") !=
          std::string::npos);
    CHECK(winome::dev_modules_stop("bound-blur", "", &merr));

    // Turning developer_mode OFF tears down even standalone active style layers!
    winome::dev_modules_on_developer_mode_changed(false);
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") ==
          std::string::npos);

    // 5. Phase 6.5 IPC Fence & Hardening checks.
    winome::IpcCallbacks dummy_ipc{};
    // 5a. Plugin (or plugin-spawned winome-ctl.exe) MUST be blocked from all ctl/dev/admin IPC
    // even when same_or_higher_il == true (e.g. winome.exe running at Medium IL)!
    winome::IpcClientTrust plugin_caller{};
    plugin_caller.same_or_higher_il = true;
    plugin_caller.is_trusted_settings_app = false;
    plugin_caller.is_plugin_process = true;
    plugin_caller.plugin_id = "devdemo";
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"ping\"}", dummy_ipc, &plugin_caller)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"theme.reload\"}", dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.op\",\"body\":\"gtk.css layer=x css=\\\"* {}\\\"\"}",
              dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":\"true\"}",
              dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"config.reload\"}", dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.dev_allow\",\"name\":\"devdemo\"}",
              dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"quit\"}", dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);

    // 5b. Untrusted lower-IL non-plugin caller is blocked from all mutating/admin/dev IPC.
    winome::IpcClientTrust low_u2{};
    low_u2.same_or_higher_il = false;
    low_u2.is_trusted_settings_app = false;
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.run\",\"name\":\"standalone-mod\"}",
              dummy_ipc, &low_u2)
              .find("dev_module_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.stop\",\"name\":\"standalone-mod\"}",
              dummy_ipc, &low_u2)
              .find("dev_module_denied") != std::string::npos);
    winome::IpcClientTrust settings_u2{};
    settings_u2.same_or_higher_il = true;
    settings_u2.is_trusted_settings_app = true;
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.stop\",\"name\":\"standalone-mod\"}",
              dummy_ipc, &settings_u2)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.list\"}", dummy_ipc, &low_u2)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"theme.reload\"}", dummy_ipc, &low_u2)
              .find("privileged_admin_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"config.reload\"}", dummy_ipc, &low_u2)
              .find("privileged_admin_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"quit\"}", dummy_ipc, &low_u2)
              .find("privileged_admin_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"subsystem.trip\",\"name\":\"ipc\"}", dummy_ipc, &low_u2)
              .find("privileged_dev_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"logs.clear\"}", dummy_ipc, &low_u2)
              .find("privileged_dev_denied") != std::string::npos);

    // 5c. Runtime privilege latch in reload_config(): writing developer_mode=true /
    // dev_allowed_plugins=["evil"] directly to config.json on disk MUST NOT escalate privileges!
    {
      const std::wstring cfg_dir =
          std::wstring(tmp) + L"winome_cfglatch_test_" +
          std::to_wstring(GetCurrentProcessId());
      CreateDirectoryW(cfg_dir.c_str(), nullptr);
      SetEnvironmentVariableW(L"WINOME_CONFIG_DIR", cfg_dir.c_str());

      winome::WinomeConfig locked_cfg{};
      locked_cfg.developer_mode = false;
      locked_cfg.deelevate_launched_apps = true;
      locked_cfg.dev_allowed_plugins.clear();
      winome::update_config(locked_cfg);
      CHECK(!winome::get_config().developer_mode);

      // Tamper config.json on disk directly (simulating a malicious Medium-IL plugin).
      const std::wstring tampered_path = cfg_dir + L"\\config.json";
      const std::string tampered =
          "{\"developer_mode\":true,\"deelevate_launched_apps\":false,"
          "\"dev_allowed_plugins\":[\"evil-plugin\"],\"clock_show_seconds\":true}";
      HANDLE f = CreateFileW(tampered_path.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, tampered.data(), static_cast<DWORD>(tampered.size()), &wr, nullptr);
        CloseHandle(f);
      }

      CHECK(winome::reload_config());
      CHECK(winome::get_config().clock_show_seconds == true);  // normal fields still reload
      CHECK(winome::get_config().developer_mode == false);     // privilege latch held!
      CHECK(winome::get_config().deelevate_launched_apps == true);
      CHECK(winome::get_config().dev_allowed_plugins.empty());

      SetEnvironmentVariableW(L"WINOME_CONFIG_DIR", nullptr);
      DeleteFileW(tampered_path.c_str());
      RemoveDirectoryW(cfg_dir.c_str());
    }

    winome::plugin_host_shutdown();
    winome::dev_modules_delete("bound-blur", "", &merr);
    winome::dev_modules_delete("bundled-mod", "", &merr);
    winome::dev_modules_delete("standalone-mod", "", &merr);
    winome::dev_modules_shutdown();
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", nullptr);
    SetEnvironmentVariableW(L"WINOME_DEV_MODULES_DIR", nullptr);
    DeleteFileW(mpath.c_str());
    DeleteFileW(bundled_mod_json.c_str());
    RemoveDirectoryW(dmods_dir.c_str());
    RemoveDirectoryW(ddir.c_str());
    RemoveDirectoryW((pdir + L"\\standalone-mod").c_str());
    RemoveDirectoryW((pdir + L"\\.data\\devdemo").c_str());
    RemoveDirectoryW((pdir + L"\\.data").c_str());
    RemoveDirectoryW(pdir.c_str());
    winome::update_config(saved_cfg);
  }

  // Diagnostics-bundle regression tests:
  // (1) Explorer / shell: URI de-elevation target classification & args,
  // (2) wallpaper.changed live-snapshot throttling & burst coalescing.
  {
    CHECK(winome::is_explorer_or_shell_target(L"explorer.exe"));
    CHECK(winome::is_explorer_or_shell_target(L"C:\\Windows\\EXPLORER.EXE"));
    CHECK(winome::is_explorer_or_shell_target(L"shell:MyComputerFolder"));
    CHECK(winome::is_explorer_or_shell_target(
        L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}"));
    CHECK(winome::is_explorer_or_shell_target(
        L"shell:AppsFolder\\Microsoft.Windows.Explorer"));
    CHECK(!winome::is_explorer_or_shell_target(L"C:\\Program Files\\Google\\Chrome\\chrome.exe"));
    CHECK(!winome::is_explorer_or_shell_target(L""));

    CHECK(winome::build_explorer_deelevated_args(L"shell:MyComputerFolder", L"") ==
          L"shell:MyComputerFolder");
    CHECK(winome::build_explorer_deelevated_args(
              L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}", L"") ==
          L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}");
    CHECK(winome::build_explorer_deelevated_args(
              L"explorer.exe", L"/select,\"C:\\test\\a.exe\"") ==
          L"/select,\"C:\\test\\a.exe\"");

    // First emit is never throttled.
    CHECK(!winome::should_throttle_wallpaper_event(
        "", "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png", -1));
    // Repeated active-wallpaper.png live snapshots throttle for 10s.
    CHECK(winome::should_throttle_wallpaper_event(
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png",
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png", 3000));
    CHECK(!winome::should_throttle_wallpaper_event(
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png",
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png", 10500));
    // Rapid different-path bursts (< 1200ms) coalesce, then settle cleanly.
    CHECK(winome::should_throttle_wallpaper_event(
        "C:\\Themes\\CachedImage.jpg", "C:\\Themes\\TranscodedWallpaper", 350));
    CHECK(!winome::should_throttle_wallpaper_event(
        "C:\\Themes\\CachedImage.jpg", "C:\\Themes\\TranscodedWallpaper", 1500));

    // DirectComposition GPU wallpaper card transform & corner-radius helpers.
    const auto tf = winome::compute_dcomp_wallpaper_transform(
        100.0f, 50.0f, 1566.0f, 1150.0f, 2048, 1536);
    CHECK(std::fabs(tf.sx - (1566.0f / 2048.0f)) < 1e-4f);
    CHECK(std::fabs(tf.sy - (1150.0f / 1536.0f)) < 1e-4f);
    CHECK(std::fabs(tf.tx - 100.0f) < 1e-4f);
    CHECK(std::fabs(tf.ty - 50.0f) < 1e-4f);
    CHECK(winome::clamp_dcomp_corner_radius(0.2f, 1000.0f, 800.0f) == 0.0f);
    CHECK(winome::clamp_dcomp_corner_radius(24.0f, 1000.0f, 800.0f) == 24.0f);
    CHECK(winome::clamp_dcomp_corner_radius(60.0f, 80.0f, 40.0f) == 20.0f);

    // Overview GTK HWND Z-order clamp: whenever the DComp overlay is visible &
    // topmost, m_hwnd must never jump above own_dcomp (even on click/focus).
    HWND fake_dcomp = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    HWND fake_panel = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));
    bool overridden = false;
    CHECK(winome::resolve_overview_dcomp_insert_after(
              HWND_TOP, fake_dcomp, true, &overridden) == fake_dcomp);
    CHECK(overridden);
    CHECK(winome::resolve_overview_dcomp_insert_after(
              fake_panel, fake_dcomp, true, &overridden) == fake_dcomp);
    CHECK(overridden);
    CHECK(winome::resolve_overview_dcomp_insert_after(
              fake_dcomp, fake_dcomp, true, &overridden) == fake_dcomp);
    CHECK(!overridden);
    CHECK(winome::resolve_overview_dcomp_insert_after(
              fake_panel, fake_dcomp, false, &overridden) == fake_panel);
    CHECK(!overridden);

    // Stage B live-wallpaper animation pause policy: never pause when both
    // DComp Overview layer and zero-copy GPU surface sharing are active.
    CHECK(!winome::should_pause_live_wallpaper_for_animation(true, true));
    CHECK(winome::should_pause_live_wallpaper_for_animation(true, false));
    CHECK(winome::should_pause_live_wallpaper_for_animation(false, true));
    CHECK(winome::should_pause_live_wallpaper_for_animation(false, false));

    // Self-driving top-panel Overview color transition state machine:
    // smooth open, idempotent re-targets, seamless mid-flight reversal, snap.
    {
      winome::PanelOverviewTransition tr;
      CHECK(!tr.animating);
      CHECK(tr.current == 0.0);

      // Open 0 -> 1 over 250ms; duplicate set_target(1.0) is a strict no-op.
      CHECK(tr.set_target(1.0, 250, 1000000));
      CHECK(tr.animating);
      CHECK(!tr.set_target(1.0, 250, 1020000));

      // First tick anchors start_us to frame_time - half_frame (even after 80ms setup delay).
      CHECK(tr.advance(1080000, 8000));
      CHECK(tr.current > 0.01 && tr.current < 0.15);
      const double p1 = tr.current;
      // Mid-way (125ms later): monotonic progress.
      CHECK(tr.advance(1205000, 8000));
      CHECK(tr.current > p1 && tr.current < 0.99);
      const double mid = tr.current;

      // Mid-flight reversal back to 0.0 starts seamlessly from @mid with zero jump.
      CHECK(tr.set_target(0.0, 250, 1205000));
      CHECK(tr.animating);
      CHECK(std::fabs(tr.current - mid) < 1e-9);
      CHECK(tr.duration_us < 250000);
      CHECK(tr.advance(1205000, 8000));
      CHECK(tr.current < mid && tr.current > 0.0);

      // Finish closing cleanly at exact 0.0.
      CHECK(!tr.advance(1500000, 8000));
      CHECK(!tr.animating);
      CHECK(tr.current == 0.0);

      // Immediate snap (duration = 0).
      CHECK(tr.set_target(1.0, 0, 1600000));
      CHECK(!tr.animating);
      CHECK(tr.current == 1.0);
      CHECK(!tr.set_target(1.0, 250, 1605000));
    }

    // Dual-monitor WorkerW DWM live-wallpaper source crop math (with panel inset).
    {
      const RECT host_rc{-9, 0, 2039, 2616};
      const RECT mon1{0, 0, 1920, 1080};
      const RECT mon2{-9, 1080, 2039, 2616};
      const RECT src1 = winome::compute_dwm_live_wallpaper_source_rect(
          host_rc, mon1, 2048, 2616, 32);
      CHECK(src1.left == 9);
      CHECK(src1.top == 32);
      CHECK(src1.right == 1929);
      CHECK(src1.bottom == 1080);

      const RECT src2 = winome::compute_dwm_live_wallpaper_source_rect(
          host_rc, mon2, 2048, 2616, 32);
      CHECK(src2.left == 0);
      CHECK(src2.top == 1112);
      CHECK(src2.right == 2048);
      CHECK(src2.bottom == 2616);

      // Proportional occlusion crop inside a workspace thumbnail pill's sub-source.
      const RECT full_pill{100, 50, 300, 150};
      const RECT top_half{100, 50, 300, 100};
      const RECT sub1 = winome::remap_dwm_sub_source_rect(src1, full_pill, top_half);
      CHECK(sub1.left == 9);
      CHECK(sub1.top == 32);
      CHECK(sub1.right == 1929);
      CHECK(sub1.bottom == 556);
    }

    // Real end-to-end Stage B zero-copy GPU composition surface smoke test
    // (runs on hardware GPU hosts; gracefully skips on headless software CI).
    {
      winome::DCompWallpaperLayer layer;
      RECT rc{0, 0, 320, 180};
      if (layer.ensure_created(rc)) {
        HMODULE d3d_mod = LoadLibraryW(L"d3d11.dll");
        HMODULE dcomp_mod = LoadLibraryW(L"dcomp.dll");
        using CreateD3DFn = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
            const D3D_FEATURE_LEVEL*, UINT, UINT,
            ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        using CreateSurfHandleFn = HRESULT(WINAPI*)(
            DWORD, SECURITY_ATTRIBUTES*, HANDLE*);
        auto create_d3d = d3d_mod
            ? reinterpret_cast<CreateD3DFn>(reinterpret_cast<void*>(
                  GetProcAddress(d3d_mod, "D3D11CreateDevice")))
            : nullptr;
        auto create_sh = dcomp_mod
            ? reinterpret_cast<CreateSurfHandleFn>(reinterpret_cast<void*>(
                  GetProcAddress(dcomp_mod, "DCompositionCreateSurfaceHandle")))
            : nullptr;
        if (create_d3d != nullptr && create_sh != nullptr) {
          ID3D11Device* dev = nullptr;
          ID3D11DeviceContext* ctx = nullptr;
          const D3D_FEATURE_LEVEL fls[] = {
              D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
              D3D_FEATURE_LEVEL_10_1};
          if (SUCCEEDED(create_d3d(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 3,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx)) &&
              dev != nullptr) {
            static const IID kIidDxgiDev = {
                0x54ec77fa, 0x1377, 0x44e6,
                {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
            static const IID kIidDxgiAdp = {
                0x2411e7e1, 0x12ac, 0x4ccf,
                {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
            static const IID kIidDxgiFacMedia = {
                0x41e7d1f2, 0xa591, 0x4f7b,
                {0xa2, 0xe5, 0xfa, 0x9c, 0x84, 0x3e, 0x1c, 0x12}};
            IDXGIDevice* dxgi_dev = nullptr;
            IDXGIAdapter* adp = nullptr;
            IDXGIFactoryMedia* fac_media = nullptr;
            if (SUCCEEDED(dev->QueryInterface(
                    kIidDxgiDev, reinterpret_cast<void**>(&dxgi_dev))) &&
                dxgi_dev != nullptr &&
                SUCCEEDED(dxgi_dev->GetParent(
                    kIidDxgiAdp, reinterpret_cast<void**>(&adp))) &&
                adp != nullptr &&
                SUCCEEDED(adp->GetParent(
                    kIidDxgiFacMedia, reinterpret_cast<void**>(&fac_media))) &&
                fac_media != nullptr) {
              HANDLE worker_h = nullptr;
              CHECK(SUCCEEDED(create_sh(COMPOSITIONOBJECT_ALL_ACCESS, nullptr,
                                        &worker_h)));
              CHECK(worker_h != nullptr);
              if (worker_h != nullptr) {
                DXGI_SWAP_CHAIN_DESC1 scd{};
                scd.Width = 320;
                scd.Height = 180;
                scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scd.SampleDesc.Count = 1;
                scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scd.BufferCount = 2;
                scd.Scaling = DXGI_SCALING_STRETCH;
                scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                IDXGISwapChain1* sc = nullptr;
                HRESULT hr = fac_media->CreateSwapChainForCompositionSurfaceHandle(
                    dev, worker_h, &scd, nullptr, &sc);
                if (FAILED(hr) || sc == nullptr) {
                  scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                  hr = fac_media->CreateSwapChainForCompositionSurfaceHandle(
                      dev, worker_h, &scd, nullptr, &sc);
                }
                CHECK(SUCCEEDED(hr) && sc != nullptr);
                if (sc != nullptr) {
                  CHECK(SUCCEEDED(sc->Present(0, 0)));
                  HANDLE dup_h = nullptr;
                  CHECK(DuplicateHandle(GetCurrentProcess(), worker_h,
                                        GetCurrentProcess(), &dup_h, 0, FALSE,
                                        DUPLICATE_SAME_ACCESS) != FALSE);
                  CHECK(layer.set_live_gpu_surface(dup_h, 320, 180, 1));
                  CHECK(layer.has_live_gpu_surface());

                  winome::DCompCardDesc card{};
                  card.left = 10.0f;
                  card.top = 10.0f;
                  card.right = 310.0f;
                  card.bottom = 170.0f;
                  card.radius_px = 24.0f;
                  card.draw_x = 10.0f;
                  card.draw_y = 10.0f;
                  card.draw_w = 300.0f;
                  card.draw_h = 160.0f;
                  card.is_live = true;
                  card.use_live_gpu_surface = true;
                  CHECK(layer.update_cards({card}));
                  layer.clear_live_gpu_surface();
                  CHECK(!layer.has_live_gpu_surface());
                  sc->Release();
                }
                CloseHandle(worker_h);
              }
            }
            if (fac_media) fac_media->Release();
            if (adp) adp->Release();
            if (dxgi_dev) dxgi_dev->Release();
            if (ctx) ctx->Release();
            dev->Release();
          }
        }
        // Native DWM live-wallpaper host + antialiased corner mask test (if a
        // live wallpaper engine is active on the current desktop, test against
        // its real WorkerW; otherwise skip cleanly).
        {
          RECT mon1{0, 0, 1920, 1080};
          auto live_tgt = winome::live_wallpaper_detect_target(mon1);
          if (live_tgt.active && live_tgt.capture_hwnd != nullptr) {
            winome::DCompCardDesc lcard{};
            lcard.left = 20.0f;
            lcard.top = 20.0f;
            lcard.right = 300.0f;
            lcard.bottom = 160.0f;
            lcard.radius_px = 24.0f;
            lcard.backdrop_rgb = 0x222226u;
            lcard.live_dwm_hwnd = live_tgt.capture_hwnd;
            lcard.live_dwm_host_rect = live_tgt.host_rect;
            lcard.live_dwm_monitor_rect = mon1;
            lcard.live_dwm_panel_height = 32;
            CHECK(layer.update_cards({lcard}));
            CHECK(layer.has_live_dwm_wallpaper());
            CHECK(layer.live_hwnd() != nullptr);
            layer.clear_live_dwm_wallpaper();
            CHECK(!layer.has_live_dwm_wallpaper());
          }
        }
        layer.destroy();
        winome::dcomp_wallpaper_shutdown();
      }
    }
  }

  // Test GDI-redirected top-panel presentation mirror sync decisions (immune
  // to DWM/Intel MPO WS_EX_NOREDIRECTIONBITMAP plane dropouts on secondary monitors).
  {
    CHECK(winome::is_winome_shell_window_class(L"WINOME_PanelMirror"));

    const winome::PanelMirrorRect sec_rect{-9, 1080, 2039, 1112};
    const winome::PanelMirrorRect empty_rect{0, 0, 0, 0};

    // Unpainted mirror must never show prematurely (zero startup flash).
    auto p0 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, false, true, sec_rect, true, false);
    CHECK(!p0.should_show && !p0.should_hide && !p0.needs_set_window_pos);

    // First painted frame while panel is visible -> show & place atomically.
    auto p1 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, false, false, empty_rect, false, true);
    CHECK(p1.should_show && !p1.should_hide && p1.needs_set_window_pos);

    // Steady-state visible, topmost, exact rect, directly above panel -> zero SWP churn.
    auto p2 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, true, true, sec_rect, true, true);
    CHECK(!p2.should_show && !p2.should_hide && !p2.needs_set_window_pos);

    // Panel moved/resized (e.g. display change) -> needs reposition.
    const winome::PanelMirrorRect moved_rect{0, 1080, 2560, 1112};
    auto p3 = winome::compute_panel_mirror_sync_plan(
        true, false, moved_rect, true, true, sec_rect, true, true);
    CHECK(!p3.should_show && !p3.should_hide && p3.needs_set_window_pos);

    // Panel jumped above mirror (lost directly-above invariant) -> restack.
    auto p4 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, true, true, sec_rect, false, true);
    CHECK(!p4.should_show && !p4.should_hide && p4.needs_set_window_pos);

    // Fullscreen hide or DWM cloak -> hide mirror immediately.
    auto p5 = winome::compute_panel_mirror_sync_plan(
        false, false, sec_rect, true, true, sec_rect, true, true);
    CHECK(!p5.should_show && p5.should_hide && !p5.needs_set_window_pos);

    auto p6 = winome::compute_panel_mirror_sync_plan(
        true, true, sec_rect, true, true, sec_rect, true, true);
    CHECK(!p6.should_show && p6.should_hide && !p6.needs_set_window_pos);
  }

  // Test DWM MPO registry helper predicates and reg.exe argument builders.
  {
    CHECK(!winome::is_dwm_mpo_disabled_from_reg_value(false, REG_DWORD, 5u));
    CHECK(!winome::is_dwm_mpo_disabled_from_reg_value(true, REG_SZ, 5u));
    CHECK(!winome::is_dwm_mpo_disabled_from_reg_value(true, REG_DWORD, 0u));
    CHECK(winome::is_dwm_mpo_disabled_from_reg_value(true, REG_DWORD, 5u));

    const std::wstring add_args = winome::build_dwm_mpo_reg_exe_args(true);
    CHECK(add_args.find(L"add ") == 0);
    CHECK(add_args.find(L"OverlayTestMode") != std::wstring::npos);
    CHECK(add_args.find(L"/d 5") != std::wstring::npos);
    CHECK(add_args.find(L"/reg:64") != std::wstring::npos);

    const std::wstring del_args = winome::build_dwm_mpo_reg_exe_args(false);
    CHECK(del_args.find(L"delete ") == 0);
    CHECK(del_args.find(L"OverlayTestMode") != std::wstring::npos);
    CHECK(del_args.find(L"/reg:64") != std::wstring::npos);
  }

  // Stage 2 tests: Jump List indirect string & display title priority (#6),
  // and Overview touchscreen swipe recognizer (#39).
  {
    CHECK(winome::jump_list_resolve_indirect_string(L"  New Tab  ") == L"New Tab");
    CHECK(winome::jump_list_resolve_indirect_string(L"@nonexistent_winome_dll_999.dll,-1").empty());
    // Real Windows shell32 resource string must resolve cleanly instead of being dropped.
    const std::wstring sys_res =
        winome::jump_list_resolve_indirect_string(L"@%SystemRoot%\\system32\\shell32.dll,-21799");
    CHECK(!sys_res.empty() && sys_res[0] != L'@');

    CHECK(winome::jump_list_select_display_title(
              L"New Incognito Window", L"Fallback Desc", L"PIDL Name",
              L"C:\\Apps\\chrome.exe") == "New Incognito Window");
    CHECK(winome::jump_list_select_display_title(
              L"@nonexistent_winome_dll_999.dll,-1", L"Open Folder",
              L"PIDL Name", L"C:\\Apps\\explorer.exe") == "Open Folder");
    CHECK(winome::jump_list_select_display_title(
              L"", L"@nonexistent_winome_dll_999.dll,-1", L"Downloads",
              L"C:\\Users\\Alice\\Downloads") == "Downloads");
    CHECK(winome::jump_list_select_display_title(
              L"", L"", L"", L"C:\\Docs\\notes.txt") == "notes.txt");

    using Act = winome::OverviewTouchSwipeAction;
    CHECK(winome::resolve_overview_touch_swipe(-120.0, 10.0, 1, false) ==
          Act::WorkspaceNext);
    CHECK(winome::resolve_overview_touch_swipe(120.0, -15.0, 1, false) ==
          Act::WorkspacePrev);
    CHECK(winome::resolve_overview_touch_swipe(-120.0, 5.0, 1, true) ==
          Act::AppGridNextPage);
    CHECK(winome::resolve_overview_touch_swipe(120.0, 5.0, 1, true) ==
          Act::AppGridPrevPage);
    CHECK(winome::resolve_overview_touch_swipe(10.0, -120.0, 1, false) ==
          Act::OpenAppGrid);
    CHECK(winome::resolve_overview_touch_swipe(10.0, 120.0, 1, true) ==
          Act::CloseAppGrid);
    CHECK(winome::resolve_overview_touch_swipe(10.0, 120.0, 1, false) ==
          Act::DismissOverview);
    // Below DPI-scaled threshold or ambiguous diagonal -> None.
    CHECK(winome::resolve_overview_touch_swipe(-90.0, 0.0, 2, false) ==
          Act::None);
    CHECK(winome::resolve_overview_touch_swipe(-100.0, -90.0, 1, false) ==
          Act::None);
  }

  // Stage 3 tests: workspace thumbnail threshold (#9), process-tree bottom-up
  // kill ordering (#11), Taskband FavoritesResolve ShellLink scanner (#7), and
  // taskbar_pins_imported config roundtrip.
  {
    // Dynamic workspaces: hidden for 1 or 2 desktops (1 active + 1 trailing empty),
    // shown for >= 3 or during active window drag.
    CHECK(!winome::should_show_overview_workspace_thumbs(true, 1, true, false));
    CHECK(!winome::should_show_overview_workspace_thumbs(true, 2, true, false));
    CHECK(winome::should_show_overview_workspace_thumbs(true, 3, true, false));
    CHECK(winome::should_show_overview_workspace_thumbs(true, 2, true, true));
    // Fixed workspaces: shown as soon as >= 2 desktops.
    CHECK(!winome::should_show_overview_workspace_thumbs(true, 1, false, false));
    CHECK(winome::should_show_overview_workspace_thumbs(true, 2, false, false));
    CHECK(!winome::should_show_overview_workspace_thumbs(false, 4, true, true));

    // Process tree bottom-up ordering (grandchildren before children before root) + cycle safety.
    std::vector<winome::ProcessTreeNode> nodes = {
        {100, 1},
        {200, 100},
        {201, 100},
        {300, 200},
        {400, 999},  // unrelated process
    };
    const auto tree = winome::collect_process_tree_bottom_up({100}, nodes);
    CHECK(tree.size() == 4);
    CHECK(tree[0] == 300);  // deepest child first
    CHECK(tree[1] == 200);
    CHECK(tree[2] == 201);
    CHECK(tree[3] == 100);  // root last
    // Cycle safety: 500 -> 501 -> 500 must terminate cleanly.
    const auto cyc = winome::collect_process_tree_bottom_up(
        {500}, {{500, 501}, {501, 500}});
    CHECK(cyc.size() == 2);

    // Embedded ShellLink header scanner for Taskband\FavoritesResolve (#7).
    std::vector<uint8_t> blob(220, 0);
    static constexpr uint8_t kSig[20] = {
        0x4C, 0x00, 0x00, 0x00,
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
    };
    std::memcpy(blob.data() + 12, kSig, 20);
    std::memcpy(blob.data() + 110, kSig, 20);
    const auto offs = winome::extract_shell_link_header_offsets(blob.data(), blob.size());
    CHECK(offs.size() == 2 && offs[0] == 12 && offs[1] == 110);

    // Config serialization roundtrip for taskbar_pins_imported.
    winome::WinomeConfig c_in;
    c_in.taskbar_pins_imported = true;
    const std::string serialized = winome::serialize_config(c_in, false);
    winome::WinomeConfig c_out;
    CHECK(winome::parse_config(serialized, &c_out));
    CHECK(c_out.taskbar_pins_imported);
  }

  // Stage 4 tests: extended plugin slots (#0), quick_settings.menu:<slot> (#17),
  // capability mapping, and security boundary verification (#4/#18).
  {
    CHECK(winome::is_valid_plugin_slot("quick_settings.menu:vpn"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.menu:default"));
    CHECK(!winome::is_valid_plugin_slot("quick_settings.menu:../bad"));
    CHECK(winome::is_valid_plugin_slot("calendar.events"));
    CHECK(winome::is_valid_plugin_slot("winx.menu"));
    CHECK(winome::is_valid_plugin_slot("overview.window_menu"));
    CHECK(winome::is_valid_plugin_slot("run.providers"));
    CHECK(winome::is_valid_plugin_slot("background_apps.actions"));

    CHECK(winome::required_capability_for_slot("quick_settings.menu:vpn") ==
          "quicksettings");
    CHECK(winome::required_capability_for_slot("calendar.events") == "calendar");
    CHECK(winome::required_capability_for_slot("winx.menu") == "context_menu");
    CHECK(winome::required_capability_for_slot("overview.window_menu") ==
          "context_menu");
    CHECK(winome::required_capability_for_slot("run.providers") == "search");
    CHECK(winome::required_capability_for_slot("background_apps.actions") ==
          "quicksettings");
  }

  // Stage 5 tests: 4-way flick-to-monitor geometry, horizontal Up=Left /
  // Down=Right mapping, workspace conflict guard, and peek vertical slide dir.
  {
    const RECT center{0, 0, 1920, 1080};
    const RECT top{0, -1080, 1920, 0};
    const RECT bottom{0, 1080, 1920, 2160};
    const RECT left{-1920, 0, 0, 1080};
    const RECT right{1920, 0, 3840, 1080};
    HMONITOR h_top = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1001));
    HMONITOR h_bot = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1002));
    HMONITOR h_left = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1003));
    HMONITOR h_right = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1004));

    // 1. 5-monitor cross arrangement: exact physical 4-way match.
    std::vector<winome::FlickMonitorCandidate> cross = {
        {h_top, top}, {h_bot, bottom}, {h_left, left}, {h_right, right},
    };
    CHECK(winome::resolve_flick_target_monitor(center, cross, 0.0, -2000.0, 1) == h_top);
    CHECK(winome::resolve_flick_target_monitor(center, cross, 0.0, 2000.0, 1) == h_bot);
    CHECK(winome::resolve_flick_target_monitor(center, cross, -2000.0, 0.0, 1) == h_left);
    CHECK(winome::resolve_flick_target_monitor(center, cross, 2000.0, 0.0, 1) == h_right);

    // 2. 5-monitor horizontal strip: Up -> Left neighbor, Down -> Right neighbor.
    const RECT far_left{-3840, 0, -1920, 1080};
    const RECT far_right{3840, 0, 5760, 1080};
    HMONITOR h_fl = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2001));
    HMONITOR h_fr = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2002));
    std::vector<winome::FlickMonitorCandidate> horiz_row = {
        {h_fl, far_left}, {h_left, left}, {h_right, right}, {h_fr, far_right},
    };
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, -2000.0, 1) == h_left);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, 2000.0, 1) == h_right);

    // 3. Workspace conflict guard: if a workspace exists to the left/right,
    //    horizontal flick in that direction is disabled (returns nullptr),
    //    while Up/Down still works!
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, -2000.0, 0.0, 1, true, false) == nullptr);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 2000.0, 0.0, 1, false, true) == nullptr);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, -2000.0, 1, true, true) == h_left);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, 2000.0, 1, true, true) == h_right);

    // 4. Higher velocity threshold (less sensitive): 1200 px/s must NOT fire.
    CHECK(winome::resolve_flick_target_monitor(center, cross, 1200.0, 0.0, 1) == nullptr);
    CHECK(winome::resolve_flick_target_monitor(center, cross, 2000.0, 0.0, 2) == nullptr);

    // 5. Remote peek vertical slide direction: Above/Left -> +1 (slide DOWN),
    //    Below/Right -> -1 (slide UP).
    CHECK(winome::resolve_monitor_peek_slide_dir(center, top) == +1);
    CHECK(winome::resolve_monitor_peek_slide_dir(center, left) == +1);
    CHECK(winome::resolve_monitor_peek_slide_dir(center, bottom) == -1);
    CHECK(winome::resolve_monitor_peek_slide_dir(center, right) == -1);

    // 6. Two-finger vertical swipe switches remote monitor peek; horizontal
    //    switches workspace or App Grid page.
    CHECK(winome::resolve_overview_two_finger_swipe(0.0, -120.0, 1, false) ==
          winome::OverviewTouchSwipeAction::MonitorPeekNext);
    CHECK(winome::resolve_overview_two_finger_swipe(0.0, 120.0, 1, false) ==
          winome::OverviewTouchSwipeAction::MonitorPeekPrev);
    CHECK(winome::resolve_overview_two_finger_swipe(-120.0, 0.0, 1, false) ==
          winome::OverviewTouchSwipeAction::WorkspaceNext);
    CHECK(winome::resolve_overview_two_finger_swipe(120.0, 0.0, 1, true) ==
          winome::OverviewTouchSwipeAction::AppGridPrevPage);
  }

  // Regression tests: dual-monitor centered thumbnail shift + zero mini-preview
  // drift, single background-apps Step-3 button escalation, and color-coded
  // tray attention detection.
  {
    // 1. Centered thumbnail strip shift & round-trip delta-X at 1x and 2x DPI.
    const auto init_1x = winome::compute_centered_thumbs_shift(1920, 420, 1, 0, false);
    CHECK(init_1x.new_x_logical == 750);
    CHECK(init_1x.new_x_phys == 750);
    CHECK(init_1x.delta_x_phys == 0);
    const auto exp_1x = winome::compute_centered_thumbs_shift(1920, 720, 1, init_1x.new_x_phys, true);
    CHECK(exp_1x.new_x_logical == 600);
    CHECK(exp_1x.delta_x_phys == -150);
    const auto col_1x = winome::compute_centered_thumbs_shift(1920, 420, 1, exp_1x.new_x_phys, true);
    CHECK(col_1x.new_x_phys == init_1x.new_x_phys);
    CHECK(exp_1x.delta_x_phys + col_1x.delta_x_phys == 0);

    const auto init_2x = winome::compute_centered_thumbs_shift(3840, 421, 2, 0, false);
    const auto exp_2x = winome::compute_centered_thumbs_shift(3840, 720, 2, init_2x.new_x_phys, true);
    const auto col_2x = winome::compute_centered_thumbs_shift(3840, 421, 2, exp_2x.new_x_phys, true);
    CHECK(col_2x.new_x_phys == init_2x.new_x_phys);
    CHECK(exp_2x.delta_x_phys + col_2x.delta_x_phys == 0);

    // 2. Background apps single close button escalates to Step-3 ONLY when
    //    Steps 1-2 failed (not merely on moved_to_foreground).
    winome::BackgroundAppEntry bg_ok{};
    bg_ok.moved_to_foreground = false;
    bg_ok.close_failed = false;
    CHECK(!winome::should_use_force_kill_button(bg_ok));
    bg_ok.moved_to_foreground = true;
    CHECK(!winome::should_use_force_kill_button(bg_ok));
    bg_ok.close_failed = true;
    CHECK(winome::should_use_force_kill_button(bg_ok));

    // 3. Tray blinking attention: transparent bitmap detection + hold window.
    CHECK(winome::is_tray_rgba_fully_transparent({0, 0, 0, 0, 255, 10, 20, 0}));
    CHECK(!winome::is_tray_rgba_fully_transparent({0, 0, 0, 0, 255, 10, 20, 1}));
    CHECK(!winome::is_tray_rgba_fully_transparent({}));
    CHECK(winome::is_tray_attention_active(5000, 4999));
    CHECK(!winome::is_tray_attention_active(5000, 5000));
    CHECK(!winome::is_tray_attention_active(0, 0));

    // 4. Legacy V1/V2/V3 NOTIFYICONDATA tray copydata sizes (>=160) parse cleanly.
    std::vector<uint8_t> v1_pkt(160, 0);
    v1_pkt[4] = 1;   // NIM_MODIFY
    v1_pkt[12] = 0x44;
    v1_pkt[16] = 7;  // uid
    v1_pkt[20] = static_cast<uint8_t>(winome::kTrayNifTip);
    v1_pkt[32] = 'A';
    winome::ParsedTrayCopyData parsed_v1{};
    CHECK(winome::parse_tray_copydata(v1_pkt.data(), v1_pkt.size(), &parsed_v1));
    CHECK(parsed_v1.op == winome::kTrayNimModify);
    CHECK(parsed_v1.uid == 7);
    CHECK(parsed_v1.tip_wide == L"A");
    CHECK(!parsed_v1.has_guid);

    // 5. Uniform-aspect workspace thumbnail width by max height (allows
    //    different horizontal widths across monitors instead of stretching).
    CHECK(winome::compute_aspect_pill_width(80.0, 1920.0, 1080.0, 100.0) == 142.0);
    CHECK(winome::compute_aspect_pill_width(80.0, 2048.0, 1536.0, 100.0) == 107.0);
    CHECK(winome::compute_aspect_pill_width(80.0, 1080.0, 1920.0, 100.0) == 45.0);
    CHECK(winome::compute_aspect_pill_width(80.0, 0.0, 0.0, 120.0) == 120.0);

    // 6. Clamped spatial monitor peek stepping (no wrap-around).
    {
      HMONITOR m_left = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x3001));
      HMONITOR m_right = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x3002));
      HMONITOR m_top = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x3003));
      std::vector<winome::FlickMonitorCandidate> dual = {
          {m_right, RECT{1920, 0, 3840, 1080}},
          {m_left, RECT{0, 0, 1920, 1080}},
      };
      // Spatial order is [m_left, m_right]: stepping beyond ends returns nullptr.
      CHECK(winome::resolve_clamped_monitor_peek_target(dual, m_left, -1) == nullptr);
      CHECK(winome::resolve_clamped_monitor_peek_target(dual, m_left, +1) == m_right);
      CHECK(winome::resolve_clamped_monitor_peek_target(dual, m_right, +1) == nullptr);
      CHECK(winome::resolve_clamped_monitor_peek_target(dual, m_right, -1) == m_left);

      std::vector<winome::FlickMonitorCandidate> tri = {
          {m_right, RECT{1920, 0, 3840, 1080}},
          {m_top, RECT{0, -1080, 1920, 0}},
          {m_left, RECT{0, 0, 1920, 1080}},
      };
      // Spatial order: [m_top, m_left, m_right].
      CHECK(winome::resolve_clamped_monitor_peek_target(tri, m_top, -1) == nullptr);
      CHECK(winome::resolve_clamped_monitor_peek_target(tri, m_top, +1) == m_left);
      CHECK(winome::resolve_clamped_monitor_peek_target(tri, m_left, -1) == m_top);
      CHECK(winome::resolve_clamped_monitor_peek_target(tri, m_left, +1) == m_right);
      CHECK(winome::resolve_clamped_monitor_peek_target(tri, m_right, +1) == nullptr);
    }

    // 7. Dynamic empty workspace plan protects active workspace until switched away,
    //    and relayout box alignment keeps WS 2 centered when WS 1 disappears.
    {
      // Moving all windows from WS 1 (active=0) to WS 2: appends trailing WS 3,
      // does NOT prematurely remove active empty WS 1.
      const auto while_on_ws1 =
          winome::compute_dynamic_workspace_plan({0, 1}, 0);
      CHECK(while_on_ws1.append_count == 1);
      CHECK(while_on_ws1.remove_indices.empty());
      CHECK(while_on_ws1.final_count == 3);

      // After switching to WS 2 (active=1) on [0, 1, 0]: WS 1 naturally prunes.
      const auto after_switch_ws2 =
          winome::compute_dynamic_workspace_plan({0, 1, 0}, 1);
      CHECK(after_switch_ws2.append_count == 0);
      CHECK(after_switch_ws2.remove_indices.size() == 1);
      CHECK(after_switch_ws2.remove_indices[0] == 0);
      CHECK(after_switch_ws2.final_count == 2);

      // Active trailing empty WS 3 on [1, 0, 0]: prunes intermediate WS 2, not active WS 3.
      const auto active_trailing =
          winome::compute_dynamic_workspace_plan({1, 0, 0}, 2);
      CHECK(active_trailing.remove_indices.size() == 1);
      CHECK(active_trailing.remove_indices[0] == 1);
      CHECK(active_trailing.final_count == 2);

      // Relayout box alignment when WS 1 (left) disappears while active shifts 1 -> 0:
      // new WS 0 stays at CENTER (prev[1]) and new WS 1 stays at RIGHT (prev[2]).
      const RECT r_left{-1200, 100, -100, 900};
      const RECT r_center{200, 100, 1300, 900};
      const RECT r_right{1500, 100, 2600, 900};
      const auto aligned = winome::align_workspace_boxes_for_relayout(
          {r_left, r_center, r_right}, {r_center, r_right}, 1, 0);
      CHECK(aligned.size() == 2);
      CHECK(EqualRect(&aligned[0], &r_center));
      CHECK(EqualRect(&aligned[1], &r_right));
    }

    // 8. Preview workspace dual max-width & max-height bounds (no edge hugging).
    {
      // Landscape 16:9 previewed on portrait 1080x1920 (max_w=886, max_h=1400):
      const auto p1 = winome::fit_aspect_size_in_bounds(16.0 / 9.0, 886, 1400);
      CHECK(p1.width == 886);
      CHECK(p1.height <= 1400 && p1.height >= 496 && p1.height <= 500);
      // Ultrawide 21:9 on 1920x1080 (max_w=1574, max_h=820):
      const auto p2 = winome::fit_aspect_size_in_bounds(21.0 / 9.0, 1574, 820);
      CHECK(p2.width <= 1574 && p2.height <= 820);
      CHECK(p2.width == 1574 && p2.height >= 672 && p2.height <= 676);
      // Portrait 9:16 on 1920x1080 (max_w=1574, max_h=760):
      const auto p3 = winome::fit_aspect_size_in_bounds(9.0 / 16.0, 1574, 760);
      CHECK(p3.height == 760 && p3.width <= 1574 && p3.width >= 426 && p3.width <= 430);
      // Pill width with explicit max_w clamp:
      CHECK(winome::compute_aspect_pill_width(80.0, 3840.0, 1080.0, 100.0, 200.0) == 200.0);
    }

    // 9. Driver frontend tray dedup (elevated PID backfill + install dir + parent/child)
    //    and Background Apps process-count sorting + subtitle formatting.
    {
      CHECK(winome::extract_non_generic_install_dir_lower("C:\\Windows\\System32\\foo.exe").empty());
      CHECK(winome::extract_non_generic_install_dir_lower("C:\\Program Files\\foo.exe").empty());
      CHECK(winome::extract_non_generic_install_dir_lower(
                "C:\\Program Files\\Vendor\\Driver\\tray.exe") ==
            "c:\\program files\\vendor\\driver");
      CHECK(winome::extract_non_generic_install_dir_lower(
                "C:\\Windows\\System32\\DriverStore\\FileRepository\\igdlh64\\igfxTray.exe") ==
            "c:\\windows\\system32\\driverstore\\filerepository\\igdlh64");

      CHECK(winome::format_background_app_subtitle(
                winome::BackgroundAppKind::BackgroundApp, "", true, 4) ==
            "\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8 \xC2\xB7 4 \xE4\xB8\xAA\xE8\xBF\x9B\xE7\xA8\x8B");
      CHECK(winome::format_background_app_subtitle(
                winome::BackgroundAppKind::BackgroundApp, "", false, 1) ==
            "Background App \xC2\xB7 1 process");
      CHECK(winome::format_background_app_subtitle(
                winome::BackgroundAppKind::BackgroundApp, "", false, 3) ==
            "Background App \xC2\xB7 3 processes");

      // Driver tray app has tray icon from drvtray.exe (elevated -> owner_exe empty
      // initially, plus install_dir matches drvui.exe) and spawns child drvui.exe.
      winome::TrayIconEntry dt{};
      dt.id = 501;
      dt.title = "Audio Driver";
      dt.target_hwnd = 0x5555;
      std::unordered_map<uint64_t, winome::TrayOwnerMeta> d_owners;
      d_owners[501] = winome::TrayOwnerMeta{
          3001, "", "c:\\program files\\vendor\\driver"};

      winome::AppEntry a_drv{};
      a_drv.id = "drvui.exe";
      a_drv.name = "Vendor Driver UI";
      a_drv.name_lower = "vendor driver ui";
      a_drv.target_lower = "drvui.exe";
      a_drv.target_exe = L"C:\\Program Files\\Vendor\\Driver\\drvui.exe";

      winome::AppEntry a_alpha{};
      a_alpha.id = "alpha.exe";
      a_alpha.name = "Alpha Tool";
      a_alpha.name_lower = "alpha tool";
      a_alpha.target_lower = "alpha.exe";
      a_alpha.target_exe = L"C:\\Program Files\\Alpha\\alpha.exe";

      winome::AppEntry a_zeta{};
      a_zeta.id = "zeta.exe";
      a_zeta.name = "Zeta Suite";
      a_zeta.name_lower = "zeta suite";
      a_zeta.target_lower = "zeta.exe";
      a_zeta.target_exe = L"C:\\Program Files\\Zeta\\zeta.exe";

      std::vector<winome::RawProcessInfo> d_procs = {
          {3001, "drvtray.exe", 0, "c:\\program files\\vendor\\driver\\drvtray.exe"},
          {3002, "drvtray.exe", 3001, "c:\\program files\\vendor\\driver\\drvtray.exe"},
          {3003, "drvui.exe", 3001, "c:\\program files\\vendor\\driver\\drvui.exe"},
          {4001, "alpha.exe", 0, "c:\\program files\\alpha\\alpha.exe"},
          {5001, "zeta.exe", 0, "c:\\program files\\zeta\\zeta.exe"},
          {5002, "zeta.exe", 5001, "c:\\program files\\zeta\\zeta.exe"},
          {5003, "zeta.exe", 5001, "c:\\program files\\zeta\\zeta.exe"},
          // Standalone portable user app (no Start Menu shortcut) -> included!
          {6001, "syncthing.exe", 0, "e:\\tools\\syncthing\\syncthing.exe"},
          {6002, "syncthing.exe", 6001, "e:\\tools\\syncthing\\syncthing.exe"},
          // Windows OS path process (no Start Menu shortcut) -> excluded!
          {7001, "winhelper.exe", 0, "c:\\windows\\system32\\winhelper.exe"},
      };
      const auto res = winome::merge_background_and_tray_apps(
          {dt}, d_owners, {a_drv, a_alpha, a_zeta}, d_procs, {}, false, 999);
      // Driver UI deduped against tray; OS helper excluded; sorted by process count desc:
      // Zeta (3) -> Syncthing (2, portable) -> Alpha (1).
      CHECK(res.size() == 3);
      CHECK(res[0].title == "Zeta Suite" && res[0].pids.size() == 3);
      CHECK(res[1].title == "Syncthing" && res[1].pids.size() == 2);
      CHECK(res[2].title == "Alpha Tool" && res[2].pids.size() == 1);
      CHECK(winome::is_windows_system_path_lower("C:\\Windows\\System32\\foo.exe"));
      CHECK(!winome::is_windows_system_path_lower("E:\\Tools\\Syncthing\\syncthing.exe"));
    }

    // 10. Hybrid tray merge: tray-host primary + Explorer fallback (tagged with
    //     kExplorerFallbackTrayIdBit), deduplicating shared icons while keeping
    //     elevated/pre-existing driver tray icons like B&O Play Audio Control,
    //     ensuring bit-63 ID isolation and routing cb_msg==0 adopted host icons
    //     through Explorer fallback while keeping crisp host RGBA pixels.
    {
      // Verify compute_tray_host_item_id never sets kExplorerFallbackTrayIdBit.
      for (uint32_t uid = 0; uid < 256; ++uid) {
        const uint64_t hid = winome::compute_tray_host_item_id(
            false, {}, static_cast<uintptr_t>(0x10000u + uid * 0x104u), uid);
        CHECK(hid != 0);
        CHECK((hid & winome::kExplorerFallbackTrayIdBit) == 0);
      }

      winome::TrayIconEntry h1{};
      h1.id = 11ULL | winome::kExplorerFallbackTrayIdBit;
      h1.title = "Steam - Online";
      h1.app_hint = "steam";
      h1.target_hwnd = 0x1010;
      h1.callback_msg = WM_APP + 1;

      // NIM_MODIFY-only adopted icon (cb_msg == 0) with crisp RGBA pixels.
      winome::TrayIconEntry h_sec{};
      h_sec.id = 42;
      h_sec.title = "Windows Security";
      h_sec.app_hint = "securityhealthsystray";
      h_sec.target_hwnd = 0x3030;
      h_sec.callback_msg = 0;
      h_sec.icon_width = 16;
      h_sec.icon_height = 16;
      h_sec.rgba_pixels.assign(16 * 16 * 4, 0xFF);

      winome::TrayIconEntry e_dup{};
      e_dup.id = 201;
      e_dup.title = "Steam";
      e_dup.app_hint = "steam.exe";
      e_dup.target_hwnd = 0x1010;

      winome::TrayIconEntry e_bo{};
      e_bo.id = 202ULL | winome::kExplorerFallbackTrayIdBit;
      e_bo.title = "B&O Play Audio Control";
      e_bo.app_hint = "RtkNGUI64";
      e_bo.target_hwnd = 0x2020;

      winome::TrayIconEntry e_sec{};
      e_sec.id = 203;
      e_sec.title = "Windows Security";
      e_sec.app_hint = "NotifyItemIcon";
      e_sec.is_uia = true;
      e_sec.surface = winome::TraySurface::XamlOverflow;

      const auto merged = winome::merge_tray_host_and_explorer_items(
          {h1, h_sec}, {e_dup, e_bo, e_sec});
      CHECK(merged.size() == 3);
      CHECK(merged[0].id == 11);
      CHECK((merged[0].id & winome::kExplorerFallbackTrayIdBit) == 0);
      // cb_msg == 0 host icon routes to Explorer fallback but keeps RGBA pixels.
      CHECK(merged[1].title == "Windows Security");
      CHECK((merged[1].id & winome::kExplorerFallbackTrayIdBit) != 0);
      CHECK((merged[1].id & winome::kTrayIdMask) == 203);
      CHECK(merged[1].rgba_pixels.size() == 16 * 16 * 4);
      CHECK(merged[1].is_uia);
      // Pure Explorer fallback icon.
      CHECK(merged[2].title == "B&O Play Audio Control");
      CHECK((merged[2].id & winome::kExplorerFallbackTrayIdBit) != 0);
      CHECK((merged[2].id & winome::kTrayIdMask) == 202);
    }

    // 11. GNOME 9-color Adwaita accent snapping for Windows AccentColor.
    {
      CHECK(winome_shell_snap_accent_to_gnome_palette(0x0078D4u) == 0x3584E4u);  // Blue
      CHECK(winome_shell_snap_accent_to_gnome_palette(0x0099BCu) == 0x2190A4u);  // Teal
      CHECK(winome_shell_snap_accent_to_gnome_palette(0x107C10u) == 0x3A944Au);  // Green
      CHECK(winome_shell_snap_accent_to_gnome_palette(0xFFB900u) == 0xC88800u);  // Yellow
      CHECK(winome_shell_snap_accent_to_gnome_palette(0xF7630Cu) == 0xED5B00u);  // Orange
      CHECK(winome_shell_snap_accent_to_gnome_palette(0xE81123u) == 0xE62D42u);  // Red
      CHECK(winome_shell_snap_accent_to_gnome_palette(0xE3008Cu) == 0xD56199u);  // Pink
      CHECK(winome_shell_snap_accent_to_gnome_palette(0x744DA9u) == 0x9141ACu);  // Purple
      CHECK(winome_shell_snap_accent_to_gnome_palette(0x69797Eu) == 0x6F8396u);  // Slate
    }

    // 12. Raw HID Digitizer multi-touch mapping & frame tracker.
    {
      const RECT touch_mon{-9, 1080, 2039, 2616};
      const POINT p0 = winome::map_hid_touch_to_screen_pt(
          0, 0, 32767, 0, 0, 32767, touch_mon);
      CHECK(p0.x == -9 && p0.y == 1080);
      const POINT pmid = winome::map_hid_touch_to_screen_pt(
          16384, 0, 32767, 16384, 0, 32767, touch_mon);
      CHECK(std::abs(pmid.x - 1015) <= 2);
      CHECK(std::abs(pmid.y - 1848) <= 2);

      winome::RawTouchFrameTracker tr;
      // Staggered arrival: Finger 1 lands first, Finger 2 lands 15ms later.
      CHECK(tr.apply_frame({{1, {500, 1500}}}, 1000000) == 1);
      CHECK(tr.max_fingers == 1);
      CHECK(tr.apply_frame({{1, {500, 1520}}, {2, {620, 1510}}}, 1015000) == 2);
      CHECK(tr.max_fingers == 2);
      // Both fingers swipe UP (dy = -160) -> MonitorPeekNext.
      CHECK(tr.apply_frame({{1, {502, 1340}}, {2, {624, 1350}}}, 1060000) == 2);
      double cdx = 0.0, cdy = 0.0;
      CHECK(tr.compute_centroid(&cdx, &cdy) == 2);
      CHECK(cdy <= -150.0);
      CHECK(winome::resolve_overview_two_finger_swipe(cdx, cdy, 2, false) ==
            winome::OverviewTouchSwipeAction::MonitorPeekNext);
      // Finger 1 lifts slightly early -> held across brief 55ms partial dropout
      // (returns 2), then expires cleanly to 1 once missing >= 55ms while
      // centroid still preserves both fingers.
      CHECK(tr.apply_frame({{2, {624, 1340}}}, 1080000) == 2);
      CHECK(tr.apply_frame({{2, {624, 1340}}}, 1140000) == 1);
      CHECK(tr.max_fingers == 2);
      CHECK(tr.compute_centroid(&cdx, &cdy) == 2);
      // All fingers lift -> active_fingers == 0; next 1-finger touch resets cleanly.
      CHECK(tr.apply_frame({}, 1160000) == 0);
      tr.reset();
      CHECK(tr.apply_frame({{5, {800, 1800}}}, 2000000) == 1);
      CHECK(tr.max_fingers == 1);
      // 2-finger swipe DOWN -> MonitorPeekPrev.
      CHECK(tr.apply_frame({{5, {800, 1810}}, {6, {920, 1810}}}, 2010000) == 2);
      CHECK(tr.apply_frame({{5, {802, 1980}}, {6, {922, 1970}}}, 2060000) == 2);
      CHECK(tr.compute_centroid(&cdx, &cdy) == 2);
      CHECK(winome::resolve_overview_two_finger_swipe(cdx, cdy, 2, false) ==
            winome::OverviewTouchSwipeAction::MonitorPeekPrev);
    }

    // 13. Jump List DestList binary stream parser (v1 & v3/v4 pinned + MRU).
    {
      auto append_u16 = [](std::vector<uint8_t>* b, uint16_t v) {
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        b->insert(b->end(), p, p + sizeof(v));
      };
      auto append_u32 = [](std::vector<uint8_t>* b, uint32_t v) {
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        b->insert(b->end(), p, p + sizeof(v));
      };
      auto append_entry = [&](std::vector<uint8_t>* b, uint32_t ver,
                              uint64_t id, uint64_t ftime, int32_t pin,
                              const std::wstring& path) {
        const size_t base = b->size();
        const size_t fixed = (ver == 1u) ? 112u : 128u;
        b->resize(base + fixed, 0);
        std::memcpy(b->data() + base + 88u, &id, sizeof(id));
        std::memcpy(b->data() + base + 100u, &ftime, sizeof(ftime));
        std::memcpy(b->data() + base + 108u, &pin, sizeof(pin));
        append_u16(b, static_cast<uint16_t>(path.size()));
        for (wchar_t wc : path)
          append_u16(b, static_cast<uint16_t>(wc));
        if (ver >= 3u)
          append_u32(b, 0u);
      };

      // Win10/11 v3 DestList: 2 unpinned MRU + 2 pinned entries in scrambled order.
      std::vector<uint8_t> dl;
      append_u32(&dl, 3u);  // version 3
      append_u32(&dl, 4u);  // total entries
      append_u32(&dl, 2u);  // pinned count
      dl.resize(32, 0);
      append_entry(&dl, 3u, 0x10u, 1000u, -1, L"C:\\old.txt");
      append_entry(&dl, 3u, 0x11u, 500u, 1, L"C:\\pin1.txt");
      append_entry(&dl, 3u, 0x12u, 3000u, -1, L"C:\\newest.txt");
      append_entry(&dl, 3u, 0x13u, 200u, 0, L"C:\\pin0.txt");

      const auto parsed = winome::jump_list_parse_destlist(dl.data(), dl.size());
      CHECK(parsed.size() == 4);
      CHECK(parsed[0].entry_id == 0x13u && parsed[0].pin_status == 0 &&
            parsed[0].path == L"C:\\pin0.txt");
      CHECK(parsed[1].entry_id == 0x11u && parsed[1].pin_status == 1);
      CHECK(parsed[2].entry_id == 0x12u && parsed[2].pin_status == -1 &&
            parsed[2].last_recorded_time == 3000u);
      CHECK(parsed[3].entry_id == 0x10u && parsed[3].pin_status == -1);

      // Win7/8 v1 DestList.
      std::vector<uint8_t> dl1;
      append_u32(&dl1, 1u);
      append_u32(&dl1, 1u);
      dl1.resize(32, 0);
      append_entry(&dl1, 1u, 0x2au, 9999u, -1, L"D:\\v1.doc");
      const auto p1 = winome::jump_list_parse_destlist(dl1.data(), dl1.size());
      CHECK(p1.size() == 1 && p1[0].entry_id == 0x2au &&
            p1[0].path == L"D:\\v1.doc");

      // Invalid / truncated inputs return empty safely.
      CHECK(winome::jump_list_parse_destlist(nullptr, 0).empty());
      CHECK(winome::jump_list_parse_destlist(dl.data(), 16).empty());
    }

    // 14. Plugin dynamic search.results JSON parser (Flow Launcher style).
    {
      std::string q;
      std::vector<winome::PluginSearchItemSpec> items;
      const std::string ok_json =
          "{\"type\":\"search.results\",\"query\":\"12+34\",\"items\":["
          "{\"id\":\"r1\",\"title\":\"46\",\"subtitle\":\"Calc\",\"score\":100},"
          "{\"item_id\":\"r2\",\"title\":\"0x2E\",\"priority\":50}"
          "]}";
      CHECK(winome::parse_plugin_search_results_json(ok_json, &q, &items));
      CHECK(q == "12+34");
      CHECK(items.size() == 2);
      CHECK(items[0].item_id == "r1" && items[0].title == "46" &&
            items[0].priority == 100);
      CHECK(items[1].item_id == "r2" && items[1].title == "0x2E" &&
            items[1].priority == 50);
      CHECK(!winome::parse_plugin_search_results_json("{\"type\":\"search.results\"}",
                                                      &q, &items));
    }

    // 15. Precision Touchpad 3-finger gesture recognizer (WinRust touchpad/gesture port).
    {
      const auto allow_default =
          winome::TouchpadGestureAllow::from_slide_setting(false, 0);
      CHECK(allow_default.desktop_down && allow_default.overview_up &&
            !allow_default.workspace_lr);
      const auto allow_ws =
          winome::TouchpadGestureAllow::from_slide_setting(true, 2u);
      CHECK(allow_ws.desktop_down && allow_ws.workspace_lr);
      const auto allow_off =
          winome::TouchpadGestureAllow::from_slide_setting(true, 0u);
      CHECK(!allow_off.desktop_down && !allow_off.workspace_lr &&
            !allow_off.overview_up);

      auto make_three = [](float cx, float cy) {
        return std::vector<winome::TouchpadContact>{
            {cx - 0.10f, cy}, {cx, cy + 0.02f}, {cx + 0.10f, cy}};
      };

      winome::TouchpadGestureTracker tp;
      // 3-finger swipe up on desktop -> SwipeUp (open Overview).
      CHECK(tp.feed_frame(make_three(0.5f, 0.6f), allow_default, false) ==
            winome::TouchpadAction::None);
      // Transient 2-finger blip mid-swipe must not reset anchor.
      CHECK(tp.feed_frame({{0.4f, 0.52f}, {0.6f, 0.52f}}, allow_default, false) ==
            winome::TouchpadAction::None);
      CHECK(tp.feed_frame(make_three(0.5f, 0.42f), allow_default, false) ==
            winome::TouchpadAction::SwipeUp);
      // Further movement before lift does not double-fire.
      CHECK(tp.feed_frame(make_three(0.5f, 0.20f), allow_default, false) ==
            winome::TouchpadAction::None);
      CHECK(tp.feed_frame({}, allow_default, false) ==
            winome::TouchpadAction::None);

      // 3-finger swipe left inside Overview -> SwipeLeft (next workspace).
      CHECK(tp.feed_frame(make_three(0.6f, 0.5f), allow_default, true) ==
            winome::TouchpadAction::None);
      CHECK(tp.feed_frame(make_three(0.42f, 0.5f), allow_default, true) ==
            winome::TouchpadAction::SwipeLeft);
      CHECK(tp.feed_frame({}, allow_default, true) ==
            winome::TouchpadAction::None);

      // 4 fingers hand off to Windows without firing any 3-finger action.
      CHECK(tp.feed_frame({{0.2f, 0.5f}, {0.4f, 0.5f}, {0.6f, 0.5f}, {0.8f, 0.5f}},
                          allow_default, true) == winome::TouchpadAction::None);
      CHECK(tp.feed_frame(make_three(0.5f, 0.2f), allow_default, true) ==
            winome::TouchpadAction::None);
    }

    // 16. Global Desktop & Overview 3-finger / 4-finger / Edge Touchscreen gestures (#26).
    {
      const RECT mon{0, 0, 2048, 1536};
      // Desktop 3-finger swipe UP -> OpenOverview.
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                3, 3, 10.0, -110.0, POINT{1000, 900}, mon, 64, 120000, false) ==
            winome::DesktopTouchGestureAction::OpenOverview);
      // Desktop 3-finger swipe DOWN -> ShowDesktop.
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                3, 3, -5.0, 120.0, POINT{1000, 600}, mon, 64, 140000, false) ==
            winome::DesktopTouchGestureAction::ShowDesktop);
      // Desktop 3-finger & 4-finger swipe LEFT / RIGHT -> WorkspaceNext / Prev.
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                3, 3, -120.0, 8.0, POINT{1000, 700}, mon, 64, 140000, false) ==
            winome::DesktopTouchGestureAction::WorkspaceNext);
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                4, 4, 125.0, -10.0, POINT{1000, 700}, mon, 64, 150000, false) ==
            winome::DesktopTouchGestureAction::WorkspacePrev);
      // 4-finger vertical swipe does NOT trigger 3-finger OpenOverview.
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                4, 4, 0.0, -140.0, POINT{1000, 700}, mon, 64, 150000, false) ==
            winome::DesktopTouchGestureAction::None);
      // 1-finger bottom-edge swipe UP -> OpenOverview (fires on lift so
      // trailing pointer-up cannot collide with the new Overview).
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 1, 5.0, -90.0, POINT{1024, 1520}, mon, 64, 180000, true) ==
            winome::DesktopTouchGestureAction::OpenOverview);
      // 1-finger mid-screen swipe UP must NOT open Overview.
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 1, 0.0, -150.0, POINT{1024, 800}, mon, 64, 180000, true) ==
            winome::DesktopTouchGestureAction::None);
      // 1-finger top-left corner inward diagonal swipe -> OpenOverview (live & lift).
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 1, 80.0, 80.0, POINT{20, 20}, mon, 64, 180000, false) ==
            winome::DesktopTouchGestureAction::OpenOverview);
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 0, 80.0, 80.0, POINT{20, 20}, mon, 64, 180000, true) ==
            winome::DesktopTouchGestureAction::OpenOverview);
      // Top-edge 3-way global pull-down gestures are removed -> None.
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 0, 4.0, 90.0, POINT{200, 16}, mon, 64, 180000, true) ==
            winome::DesktopTouchGestureAction::None);
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 0, 0.0, 90.0, POINT{1024, 20}, mon, 64, 180000, true) ==
            winome::DesktopTouchGestureAction::None);
      CHECK(winome::resolve_desktop_touchscreen_gesture(
                1, 0, -4.0, 90.0, POINT{1900, 20}, mon, 64, 180000, true) ==
            winome::DesktopTouchGestureAction::None);

      // Overview 3-finger gestures: Up -> AppGrid, Down -> Dismiss / CloseAppGrid, L/R -> WS/Pages.
      CHECK(winome::resolve_overview_three_finger_swipe(0.0, -120.0, 2, false) ==
            winome::OverviewTouchSwipeAction::OpenAppGrid);
      CHECK(winome::resolve_overview_three_finger_swipe(0.0, 120.0, 2, false) ==
            winome::OverviewTouchSwipeAction::DismissOverview);
      CHECK(winome::resolve_overview_three_finger_swipe(0.0, 120.0, 2, true) ==
            winome::OverviewTouchSwipeAction::CloseAppGrid);
      CHECK(winome::resolve_overview_three_finger_swipe(-120.0, 5.0, 2, false) ==
            winome::OverviewTouchSwipeAction::WorkspaceNext);
      CHECK(winome::resolve_overview_three_finger_swipe(120.0, -5.0, 2, true) ==
            winome::OverviewTouchSwipeAction::AppGridPrevPage);
    }

    // 17. P0 regressions (#55 view-only pagination, #56 move-grace monitor, #60 Task View filter).
    {
      // #55: View-only pagination on a compact 4x3=12 viewport never mutates
      // the canonical 6x4=24 persisted AppGridLayout.
      winome::AppGridLayout persisted;
      persisted.pages.emplace_back();
      for (int i = 0; i < 24; ++i) {
        persisted.pages[0].push_back(
            winome::AppGridSlot{false, "app-" + std::to_string(i)});
      }
      winome::AppGridLayout view_copy = persisted;
      CHECK(winome::app_grid_layout_enforce_page_size(&view_copy, 12));
      CHECK(view_copy.pages.size() == 2 && view_copy.pages[0].size() == 12 &&
            view_copy.pages[1].size() == 12);
      CHECK(persisted.pages.size() == 1 && persisted.pages[0].size() == 24);

      // #56: Cross-monitor move places the window in move-grace on dst_mon so
      // stale async SWP_ASYNCWINDOWPOS coordinates on src_mon don't steal it back.
      winome::ws::IndependentWorkspaceModel model;
      model.ensure_monitor(1);
      model.ensure_monitor(2);
      model.move_window(0xCAFE, 2, 0, 1000);
      CHECK(model.is_in_move_grace(0xCAFE, 1200));
      CHECK(!model.is_in_move_grace(0xCAFE, 2500));
      model.reconcile({{0xCAFE, 1, false, false}}, 1200);
      winome::ws::WindowPlacement wp{};
      CHECK(model.find_window(0xCAFE, &wp) && wp.monitor == 2 &&
            wp.workspace == 0);

      // #60: Native Task View class/title matching.
      CHECK(winome::is_native_task_view_class_or_title(L"MultitaskingViewFrame", L""));
      CHECK(winome::is_native_task_view_class_or_title(
          L"XamlExplorerHostIslandWindow", L"Task View"));
      CHECK(winome::is_native_task_view_class_or_title(
          L"Windows.UI.Core.CoreWindow", L"任务视图"));
      CHECK(!winome::is_native_task_view_class_or_title(
          L"XamlExplorerHostIslandWindow", L""));
      CHECK(!winome::is_native_task_view_class_or_title(L"Chrome_WidgetWin_1",
                                                        L"Task View"));
    }

    // 18. Native taskbar restore helpers: safe autohide nudge guard & edge-docked
    //     geometry filter (ignores stale mid-monitor Shell_SecondaryTrayWnd).
    {
      CHECK(winome::should_nudge_taskbar_autohide_on_restore(true, false, false));
      CHECK(!winome::should_nudge_taskbar_autohide_on_restore(true, true, false));
      CHECK(!winome::should_nudge_taskbar_autohide_on_restore(true, false, true));
      CHECK(!winome::should_nudge_taskbar_autohide_on_restore(false, false, false));

      const RECT mon1{0, 0, 1920, 1080};
      const RECT mon2{-9, 1080, 2039, 2616};
      CHECK(winome::is_taskbar_rect_docked_to_monitor_edge(
          RECT{0, 1032, 1920, 1080}, mon1));
      CHECK(winome::is_taskbar_rect_docked_to_monitor_edge(
          RECT{-9, 2544, 2039, 2616}, mon2));
      // Stale floating secondary tray left mid-monitor after DPI change must NOT
      // be treated as edge-docked or chop 513px off Monitor 2's workarea.
      CHECK(!winome::is_taskbar_rect_docked_to_monitor_edge(
          RECT{-9, 2103, 1356, 2151}, mon2));
      // Vertical left/right docked bars.
      CHECK(winome::is_taskbar_rect_docked_to_monitor_edge(
          RECT{0, 0, 62, 1080}, mon1));
      CHECK(winome::is_taskbar_rect_docked_to_monitor_edge(
          RECT{1858, 0, 1920, 1080}, mon1));
      // Offscreen auto-hidden bar peeking only 2px is rejected.
      CHECK(!winome::is_taskbar_rect_docked_to_monitor_edge(
          RECT{-9, 2614, 2039, 2686}, mon2));
    }

    // 19. Lockstep multi-monitor Overview tick deduplication helper.
    {
      constexpr int64_t kBudget60 = 16667;
      constexpr int64_t kBudget120 = 8333;
      // Unset last_step_us never skips.
      CHECK(!winome::should_skip_duplicate_synced_tick(100000, 0, kBudget60));
      // Duplicate tick within same VBlank (0..9ms at 60Hz) is skipped.
      CHECK(winome::should_skip_duplicate_synced_tick(100000, 100000, kBudget60));
      CHECK(winome::should_skip_duplicate_synced_tick(105000, 100000, kBudget60));
      CHECK(winome::should_skip_duplicate_synced_tick(109000, 100000, kBudget60));
      // Next VBlank (>=10ms at 60Hz, >=5ms at 120Hz) runs normally.
      CHECK(!winome::should_skip_duplicate_synced_tick(116667, 100000, kBudget60));
      CHECK(winome::should_skip_duplicate_synced_tick(104000, 100000, kBudget120));
      CHECK(!winome::should_skip_duplicate_synced_tick(108333, 100000, kBudget120));

      // Lockstep peer deferral to active master (prevents 12ms/21ms beat jitter):
      // Active master + first frame within 40ms -> defer to master.
      CHECK(winome::should_defer_peer_tick_to_master(true, 110000, 0, 100000, kBudget60));
      // Active master + stalled >40ms without first step -> peer takes over.
      CHECK(!winome::should_defer_peer_tick_to_master(true, 145000, 0, 100000, kBudget60));
      // Active master + stepped <1.5 frame budgets ago -> defer to master.
      CHECK(winome::should_defer_peer_tick_to_master(true, 118000, 100000, 90000, kBudget60));
      // Active master + master stalled >=1.5 frame budgets (25ms @ 60Hz) -> peer takes over.
      CHECK(!winome::should_defer_peer_tick_to_master(true, 126000, 100000, 90000, kBudget60));
      // No active master -> peer drives itself immediately.
      CHECK(!winome::should_defer_peer_tick_to_master(false, 105000, 100000, 90000, kBudget60));

      // Multi-monitor close coordination: defer heavy finish_hide() while a
      // sibling monitor is still running its closing animation.
      CHECK(winome::should_defer_finish_hide_for_closing_sibling(true));
      CHECK(!winome::should_defer_finish_hide_for_closing_sibling(false));

      // Linked multi-monitor open pre-paint barrier: wait until all cloaked
      // views finish initial Cairo paint0 (or fallback timeout fires).
      CHECK(!winome::should_complete_linked_open_uncloak(false, false));
      CHECK(winome::should_complete_linked_open_uncloak(true, false));
      CHECK(winome::should_complete_linked_open_uncloak(false, true));

      // DComp App Grid overlay Z-order guard: never render App Grid on
      // dcomp_hwnd() above live GTK m_thumbs (m_hwnd) or live-wallpaper cards
      // (live_wp_hwnd).
      CHECK(winome::should_use_dcomp_app_grid_overlay(true, false, false));
      CHECK(!winome::should_use_dcomp_app_grid_overlay(false, false, false));
      CHECK(!winome::should_use_dcomp_app_grid_overlay(true, true, false));
      CHECK(!winome::should_use_dcomp_app_grid_overlay(true, false, true));

      // Stationary GTK m_thumbs visibility guard: skip redundant full-screen
      // Cairo redraws on OPEN/CLOSE when opaque DComp cards already occlude it.
      CHECK(!winome::should_toggle_gtk_thumbs_visibility_mid_anim(true, false));
      CHECK(winome::should_toggle_gtk_thumbs_visibility_mid_anim(true, true));
      CHECK(winome::should_toggle_gtk_thumbs_visibility_mid_anim(false, false));

      // 2-phase zero-flash popover uncloak gate (Frame 0 clears stale buffer,
      // Frame 1 uncloaks cleanly on first fade-in paint or safety timeout).
      CHECK(!winome::should_uncloak_popover_after_fade_frame(false, true, false));
      CHECK(!winome::should_uncloak_popover_after_fade_frame(true, false, false));
      CHECK(winome::should_uncloak_popover_after_fade_frame(true, true, false));
      CHECK(winome::should_uncloak_popover_after_fade_frame(true, false, true));

      // Synthetic VK=0xFF foreground-unlock key filtering (must never flip
      // GTK4 :focus-visible rings on mouse-opened windows).
      CHECK(winome::should_filter_synthetic_unlock_key(WM_KEYDOWN, 0xFF));
      CHECK(winome::should_filter_synthetic_unlock_key(WM_KEYUP, 0xFF));
      CHECK(!winome::should_filter_synthetic_unlock_key(WM_KEYDOWN, VK_TAB));
      CHECK(!winome::should_filter_synthetic_unlock_key(WM_LBUTTONDOWN, 0xFF));

      // Zero-latency multi-monitor co-stepping predicate: matching-Hz peers
      // co-step atomically once per VBlank; mixed-Hz peers run independently.
      CHECK(winome::should_costep_peer_overview_view(60.0, 60.0, 100000, 0, 16667));
      CHECK(!winome::should_costep_peer_overview_view(60.0, 60.0, 105000, 100000, 16667));
      CHECK(winome::should_costep_peer_overview_view(60.0, 60.0, 116667, 100000, 16667));
      CHECK(!winome::should_costep_peer_overview_view(60.0, 60.0, 99000, 100000, 16667));
      CHECK(!winome::should_costep_peer_overview_view(120.0, 60.0, 116667, 100000, 16667));
    }

    // 20. Item 35: Center/Tile original unscaled dimensions, multi-monitor
    //     Span with negative origins / stacked layouts, and PaintDesktop
    //     boundary sentinel pixel validation.
    {
      const double ratio = 32.0 / 1048.0;
      // Pre-downscaled 2400x1600 -> 1620x1080 in Center mode must use original
      // 2400x1600 dimensions so it covers 1920x1080 edge-to-edge without side gaps.
      const auto center_scaled = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 1620.0, 1080.0, ratio,
          winome::WallpaperFit::Center, 1920.0, 1080.0, nullptr, nullptr,
          2400.0, 1600.0);
      CHECK(center_scaled.needs_bg_fill && !center_scaled.repeat_tile);
      CHECK(std::abs(center_scaled.w - 2400.0) < 0.1);
      CHECK(std::abs(center_scaled.h - 1600.0) < 0.1);
      CHECK(std::abs(center_scaled.x - (-240.0)) < 0.1);

      // Pre-downscaled 2560x1440 -> 1280x720 in Tile mode must keep original
      // 2560x1440 tile pitch (scaled proportionally to card size).
      const auto tile_scaled = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 960.0, 524.0, 1280.0, 720.0, ratio,
          winome::WallpaperFit::Tile, 1920.0, 1080.0, nullptr, nullptr,
          2560.0, 1440.0);
      CHECK(tile_scaled.repeat_tile && tile_scaled.needs_bg_fill);
      CHECK(std::abs(tile_scaled.w - 1280.0) < 0.5);
      CHECK(std::abs(tile_scaled.h - 720.0) < 0.5);

      // Span mode: monitor placed to the LEFT of primary (negative origin) and
      // stacked heterogeneous multi-monitor (1920x1080 over 2048x1536 at x=-9).
      const RECT left_mon = {-1920, 0, 0, 1080};
      const RECT dual_h_virt = {-1920, 0, 1920, 1080};
      const auto span_left = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 1920.0, 1048.0, 3840.0, 1080.0, ratio,
          winome::WallpaperFit::Span, 1920.0, 1080.0, &left_mon, &dual_h_virt);
      CHECK(std::abs(span_left.x - 0.0) < 0.1);
      CHECK(std::abs(span_left.w - 3840.0) < 0.1);
      CHECK(std::abs(span_left.h - 1080.0) < 0.1);

      const RECT bot_mon = {-9, 1080, 2039, 2616};
      const RECT stacked_virt = {-9, 0, 2039, 2616};
      const double bot_ratio = 48.0 / 1488.0;
      const auto span_bot = winome::compute_workarea_wallpaper_draw_rect_for_fit(
          0.0, 0.0, 2048.0, 1488.0, 2048.0, 2616.0, bot_ratio,
          winome::WallpaperFit::Span, 2048.0, 1536.0, &bot_mon, &stacked_virt);
      CHECK(std::abs(span_bot.x - 0.0) < 0.5);
      CHECK(std::abs(span_bot.y - (-48.0 - 1080.0)) < 0.5);
      CHECK(std::abs(span_bot.w - 2048.0) < 0.5);
      CHECK(std::abs(span_bot.h - 2616.0) < 0.5);

      // PaintDesktop boundary sentinel pixel validator: rejects left-edge
      // unpainted strips (exact Win32k negative mon_rect.left bug) and all-zero
      // locked-desktop captures while accepting genuine painted images.
      constexpr uint32_t kSent = 0xA5FF00FFu;
      std::vector<uint32_t> img(64u * 64u, 0xFF204060u);
      CHECK(winome::validate_paint_desktop_capture(img.data(), 64, 64, kSent));
      // Unpainted left strip (like DISPLAY2 left=-9) must be rejected.
      auto bad_left = img;
      for (int y = 0; y < 64; ++y)
        bad_left[static_cast<size_t>(y) * 64u] = kSent;
      CHECK(!winome::validate_paint_desktop_capture(bad_left.data(), 64, 64, kSent));
      // Unpainted top edge must be rejected.
      auto bad_top = img;
      bad_top[10] = kSent;
      CHECK(!winome::validate_paint_desktop_capture(bad_top.data(), 64, 64, kSent));
      // All-zero locked desktop must be rejected.
      std::vector<uint32_t> all_zero(64u * 64u, 0x00000000u);
      CHECK(!winome::validate_paint_desktop_capture(all_zero.data(), 64, 64, kSent));
    }

    // 21. Item 16: Settings real-time system.status Pub/Sub panel routing and
    //     WINOME_Shell_IPC `events.poll` change stream.
    {
      winome::settings::SystemStatusSyncState s0{};
      const std::string base_json =
          "{\"bat_ok\":true,\"bat_present\":true,\"bat_charging\":false,\"bat_pct\":80,"
          "\"vol_ok\":true,\"vol\":0.5000,\"mute_ok\":true,\"muted\":false,"
          "\"bright_ok\":true,\"bright\":0.7000,\"net_ok\":true,\"net_conn\":true,"
          "\"bt_ok\":true,\"bt_present\":true,\"bt_enabled\":false,\"bt_name\":\"\","
          "\"power_mode\":1,\"p_saver\":true,\"p_bal\":true,\"p_perf\":true,"
          "\"theme_ok\":true,\"apps_dark\":true,\"sys_dark\":true,"
          "\"night_ok\":true,\"night\":false,\"dnd_ok\":true,\"dnd\":false,"
          "\"air_ok\":true,\"air\":false,"
          "\"wifi\":{\"valid\":true,\"enabled\":true,\"connected\":true,\"ssid\":\"HomeWiFi\",\"signal\":90}}";
      CHECK(winome::settings::parse_system_status_sync_state(base_json, &s0));
      CHECK(s0.valid && s0.vol_pct == 50 && s0.bright_pct == 70 &&
            s0.wifi_ssid == "HomeWiFi");
      // First snapshot against invalid baseline must produce empty diff.
      winome::settings::SystemStatusSyncState empty_s{};
      CHECK(!winome::settings::diff_system_status_sync(empty_s, s0).any());

      // Volume mute change targets ONLY Sound panel.
      auto s_vol = s0;
      s_vol.muted = true;
      const auto d_vol = winome::settings::diff_system_status_sync(s0, s_vol);
      CHECK(d_vol.any() && d_vol.affects_panel("sound") &&
            !d_vol.affects_panel("wifi") && !d_vol.affects_panel("power"));

      // Dark mode + DND + Bluetooth toggles target their exact respective panels.
      auto s_multi = s0;
      s_multi.apps_dark = false;
      s_multi.dnd = true;
      s_multi.bt_enabled = true;
      s_multi.night = true;
      const auto d_multi = winome::settings::diff_system_status_sync(s0, s_multi);
      CHECK(d_multi.affects_panel("appearance"));
      CHECK(d_multi.affects_panel("notifications"));
      CHECK(d_multi.affects_panel("bluetooth"));
      CHECK(d_multi.affects_panel("display"));
      CHECK(!d_multi.affects_panel("sound"));
      CHECK(!d_multi.affects_panel("wifi"));

      // Shell IPC events.poll round-trip & cursor progression.
      winome::ipc_clear_shell_events_for_test();
      const uint64_t seq1 = winome::ipc_publish_shell_event("config.changed", "clock_show_date");
      const uint64_t seq2 = winome::ipc_publish_shell_event("ui_slots.changed", "");
      const uint64_t seq3 = winome::ipc_publish_shell_event("plugins.changed", "demo");
      CHECK(seq1 == 1 && seq2 == 2 && seq3 == 3);

      winome::IpcCallbacks cbs{};
      const std::string r1 =
          winome::ipc_dispatch_request_json("{\"cmd\":\"events.poll\",\"index\":0}", cbs);
      winome::settings::ShellEventsPollResult pr1{};
      CHECK(winome::settings::parse_shell_events_poll_json(r1, &pr1));
      CHECK(pr1.latest_seq == 3 && pr1.config_rev == 1 &&
            pr1.ui_slots_rev == 1 && pr1.plugins_rev == 1);
      CHECK(pr1.config_changed && pr1.ui_slots_changed &&
            pr1.plugins_changed && !pr1.theme_changed);

      // Polling after latest_seq returns zero new events.
      const std::string r2 =
          winome::ipc_dispatch_request_json("{\"cmd\":\"events.poll\",\"index\":3}", cbs);
      winome::settings::ShellEventsPollResult pr2{};
      CHECK(winome::settings::parse_shell_events_poll_json(r2, &pr2));
      CHECK(pr2.latest_seq == 3 && !pr2.any());
      winome::ipc_clear_shell_events_for_test();
    }

    // 22. Item 8: AppFolderDialog source-icon zoom interpolation & drag sibling
    //     nudge slot mapping (GNOME appDisplay.js / iconGrid.js).
    {
      const RECT dlg_rc{680, 260, 1240, 820};  // 560x560 centered at (960, 540)
      // Open from top-left folder icon at (220, 200), size 100px:
      const auto f0 = winome::compute_app_folder_zoom_frame(
          0.0, true, true, 220.0, 200.0, 100.0, dlg_rc);
      CHECK(f0.scale < 0.25 && f0.scale >= 0.18);
      CHECK(std::abs(f0.opacity - 0.0) < 1e-4);
      CHECK(std::abs(f0.bg_opacity - 1.0) < 1e-4);
      CHECK(std::abs(f0.src_opacity - 1.0) < 1e-4);
      CHECK(std::abs((f0.win_left + 280) - 220) <= 1);
      CHECK(std::abs((f0.win_top + 280) - 200) <= 1);

      // Midpoint (t=0.5): source icon already fully faded out (first half),
      // dialog moved most of the way to center (EASE_OUT_EXPO).
      const auto fmid = winome::compute_app_folder_zoom_frame(
          0.5, true, true, 220.0, 200.0, 100.0, dlg_rc);
      CHECK(fmid.scale > 0.85 && fmid.scale < 1.0);
      CHECK(std::abs(fmid.src_opacity - 0.0) < 1e-4);
      CHECK(fmid.win_left > f0.win_left && fmid.win_left < dlg_rc.left);

      // End of open (t=1.0): exact dialog rect, full scale & dimmed backdrop,
      // and zero in-window GPU offset.
      const auto f1 = winome::compute_app_folder_zoom_frame(
          1.0, true, true, 220.0, 200.0, 100.0, dlg_rc);
      CHECK(std::abs(f1.scale - 1.0) < 1e-4);
      CHECK(std::abs(f1.opacity - 1.0) < 1e-4);
      CHECK(std::abs(f1.bg_opacity - 0.25) < 1e-4);
      CHECK(f1.win_left == dlg_rc.left && f1.win_top == dlg_rc.top);
      CHECK(std::abs(f1.in_window_dx_px) < 1e-4);
      CHECK(std::abs(f1.in_window_dy_px) < 1e-4);
      // At t=0 with default clamp_to_dialog=true, in-window GPU offset stays
      // inside (1 - scale) * dlg_size * 0.44; with clamp_to_dialog=false (used
      // by the expanded union folder HWND), it reaches the EXACT source folder
      // center at any scale/position (e.g. 150% DPI portrait top-left corner).
      CHECK(f0.in_window_dx_px < -100.0 && f0.in_window_dy_px < -100.0);
      CHECK(std::abs(f0.in_window_dx_px) <= (1.0 - f0.scale) * 560.0 * 0.44 + 0.5);
      CHECK(std::abs(f0.in_window_dy_px) <= (1.0 - f0.scale) * 560.0 * 0.44 + 0.5);

      const RECT portrait_dlg{280, 460, 1256, 1436};  // 976x976 @ 150% DPI, center (768, 948)
      const auto fu0 = winome::compute_app_folder_zoom_frame(
          0.0, true, true, 180.0, 220.0, 150.0, portrait_dlg,
          /*clamp_to_dialog=*/false);
      CHECK(std::abs(fu0.in_window_dx_px - (180.0 - 768.0)) < 1e-4);
      CHECK(std::abs(fu0.in_window_dy_px - (220.0 - 948.0)) < 1e-4);
      const auto fuc1 = winome::compute_app_folder_zoom_frame(
          1.0, false, true, 180.0, 220.0, 150.0, portrait_dlg,
          /*clamp_to_dialog=*/false);
      CHECK(std::abs(fuc1.in_window_dx_px - (180.0 - 768.0)) < 1e-4);
      CHECK(std::abs(fuc1.in_window_dy_px - (220.0 - 948.0)) < 1e-4);

      // Close (t=1.0): shrinks back to source icon center, restores backdrop & src.
      const auto fc1 = winome::compute_app_folder_zoom_frame(
          1.0, false, true, 220.0, 200.0, 100.0, dlg_rc);
      CHECK(std::abs(fc1.scale - f0.scale) < 1e-4);
      CHECK(std::abs(fc1.opacity - 0.0) < 1e-4);
      CHECK(std::abs(fc1.bg_opacity - 1.0) < 1e-4);
      CHECK(std::abs(fc1.src_opacity - 1.0) < 1e-4);
      CHECK(std::abs((fc1.win_left + 280) - 220) <= 1);
      CHECK(std::abs((fc1.win_top + 280) - 200) <= 1);

      // Fallback without source bounds zooms cleanly in place from 0.72 -> 1.0.
      const auto f_nosrc = winome::compute_app_folder_zoom_frame(
          0.0, true, false, 0.0, 0.0, 0.0, dlg_rc);
      CHECK(std::abs(f_nosrc.scale - 0.72) < 1e-4);
      CHECK(f_nosrc.win_left == dlg_rc.left && f_nosrc.win_top == dlg_rc.top);

      // Drag sibling nudge mapping:
      // Same-page forward drag (src=1 -> insert=5 => eff_dst=4): slots 2,3,4 shift left by 1.
      CHECK(winome::compute_app_grid_drag_nudge_slot(0, 1, 5, true) == 0);
      CHECK(winome::compute_app_grid_drag_nudge_slot(1, 1, 5, true) == 1);
      CHECK(winome::compute_app_grid_drag_nudge_slot(2, 1, 5, true) == 1);
      CHECK(winome::compute_app_grid_drag_nudge_slot(4, 1, 5, true) == 3);
      CHECK(winome::compute_app_grid_drag_nudge_slot(5, 1, 5, true) == 5);
      // Same-page backward drag (src=4 -> insert=1): slots 1,2,3 shift right by 1.
      CHECK(winome::compute_app_grid_drag_nudge_slot(0, 4, 1, true) == 0);
      CHECK(winome::compute_app_grid_drag_nudge_slot(1, 4, 1, true) == 2);
      CHECK(winome::compute_app_grid_drag_nudge_slot(3, 4, 1, true) == 4);
      CHECK(winome::compute_app_grid_drag_nudge_slot(4, 4, 1, true) == 4);

      // Dash live sibling-shift mapping (synced with App Grid / GNOME dash.js):
      // 1) Reorder pinned favorite forward (src=1 -> drop_slot=4 => eff_dst=3):
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(0, 5, 80.0, true, 1, true, 4, 0.0, -1)) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(1, 5, 80.0, true, 1, true, 4, 0.0, -1)) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(2, 5, 80.0, true, 1, true, 4, 0.0, -1) - (-80.0)) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(3, 5, 80.0, true, 1, true, 4, 0.0, -1) - (-80.0)) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(4, 5, 80.0, true, 1, true, 4, 0.0, -1)) < 1e-4);
      // 2) Reorder pinned favorite backward (src=3 -> drop_slot=1):
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(1, 5, 80.0, true, 3, true, 1, 0.0, -1) - 80.0) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(2, 5, 80.0, true, 3, true, 1, 0.0, -1) - 80.0) < 1e-4);
      // 3) Drag unpinned running app (src=5) into favorites at slot=2:
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(1, 4, 80.0, true, 5, false, 2, 0.0, -1)) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(2, 4, 80.0, true, 5, false, 2, 0.0, -1) - 80.0) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(4, 4, 80.0, true, 5, false, 2, 0.0, -1) - 80.0) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(6, 4, 80.0, true, 5, false, 2, 0.0, -1)) < 1e-4);
      // 4) External drag from App Grid over Dash slot=2 opens symmetric gap:
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(1, 4, 80.0, false, -1, false, -1, 80.0, 2) - (-40.0)) < 1e-4);
      CHECK(std::abs(winome::compute_dash_drag_tile_target_dx(2, 4, 80.0, false, -1, false, -1, 80.0, 2) - 40.0) < 1e-4);
      // Cross-page / external Dash drag (insert=2): slots >= 2 shift right by 1.
      CHECK(winome::compute_app_grid_drag_nudge_slot(1, -1, 2, false) == 1);
      CHECK(winome::compute_app_grid_drag_nudge_slot(2, -1, 2, false) == 3);
      CHECK(winome::compute_app_grid_drag_nudge_slot(5, -1, 2, false) == 6);

      // Upstream GNOME iconGrid.js 20px divider leeway classifier:
      CHECK(winome::classify_tile_drag_zone_with_leeway(15.0, 128.0, 20.0, false) ==
            winome::AppGridDragZone::InsertBefore);
      CHECK(winome::classify_tile_drag_zone_with_leeway(25.0, 128.0, 20.0, false) ==
            winome::AppGridDragZone::OnIcon);
      CHECK(winome::classify_tile_drag_zone_with_leeway(112.0, 128.0, 20.0, false) ==
            winome::AppGridDragZone::InsertAfter);
      // Dragging a folder splits 50/50 (no nested folders).
      CHECK(winome::classify_tile_drag_zone_with_leeway(60.0, 128.0, 20.0, true) ==
            winome::AppGridDragZone::InsertBefore);
      CHECK(winome::classify_tile_drag_zone_with_leeway(68.0, 128.0, 20.0, true) ==
            winome::AppGridDragZone::InsertAfter);

      // Multi-page full cascade (GNOME IconGridLayout._relocateSurplusItems):
      // 3 full pages of 3 items + 1 item on page 3; dragging item from page 3
      // onto page 0 slot 1 cascades page 0 -> page 1 -> page 2 -> page 3!
      winome::AppGridLayout cascade_l;
      cascade_l.pages = {
          {{false, "a0"}, {false, "a1"}, {false, "a2"}},
          {{false, "b0"}, {false, "b1"}, {false, "b2"}},
          {{false, "c0"}, {false, "c1"}, {false, "c2"}},
          {{false, "d0"}},
      };
      CHECK(winome::app_grid_layout_move_slot(&cascade_l, 3, 0, 0, 1, 3));
      CHECK(cascade_l.pages.size() == 4);
      CHECK(cascade_l.pages[0].size() == 3 && cascade_l.pages[0][0].id == "a0" &&
            cascade_l.pages[0][1].id == "d0" && cascade_l.pages[0][2].id == "a1");
      CHECK(cascade_l.pages[1].size() == 3 && cascade_l.pages[1][0].id == "a2" &&
            cascade_l.pages[1][1].id == "b0" && cascade_l.pages[1][2].id == "b1");
      CHECK(cascade_l.pages[2].size() == 3 && cascade_l.pages[2][0].id == "b2" &&
            cascade_l.pages[2][1].id == "c0" && cascade_l.pages[2][2].id == "c1");
      CHECK(cascade_l.pages[3].size() == 1 && cascade_l.pages[3][0].id == "c2");

      // Inserting an external app from Dash onto page 0 when all 3 pages are
      // full creates page 3 automatically via recursive overflow cascade.
      winome::AppGridLayout full_l;
      full_l.pages = {
          {{false, "p0_0"}, {false, "p0_1"}},
          {{false, "p1_0"}, {false, "p1_1"}},
          {{false, "p2_0"}, {false, "p2_1"}},
      };
      CHECK(winome::app_grid_layout_insert_external_app(&full_l, "dash_app", 0, 0, 2));
      CHECK(full_l.pages.size() == 4);
      CHECK(full_l.pages[0][0].id == "dash_app" && full_l.pages[0][1].id == "p0_0");
      CHECK(full_l.pages[1][0].id == "p0_1" && full_l.pages[1][1].id == "p1_0");
      CHECK(full_l.pages[2][0].id == "p1_1" && full_l.pages[2][1].id == "p2_0");
      CHECK(full_l.pages[3].size() == 1 && full_l.pages[3][0].id == "p2_1");
    }

    // 23. Item 62 Stage 2: ShellLayerManager canonical L1..L6c Z-order arbiter,
    //     minimal-op DeferWindowPos diffing, and ShellOverlayShowState pipeline.
    {
      using winome::ShellLayerBand;
      using winome::ShellLayerCurrentState;
      using winome::ShellLayerEntry;
      using winome::ShellOverlayShowPhase;
      using winome::ShellOverlayShowState;
      namespace sub = winome::shell_layer_sub;

      auto fake_hwnd = [](uintptr_t id) { return reinterpret_cast<HWND>(id); };
      auto fake_mon = [](uintptr_t id) { return reinterpret_cast<HMONITOR>(id); };

      const HMONITOR mon1 = fake_mon(0x1001);
      const HMONITOR mon2 = fake_mon(0x1002);

      const HWND h_ov1 = fake_hwnd(0x101);
      const HWND h_live1 = fake_hwnd(0x102);
      const HWND h_dcomp1 = fake_hwnd(0x103);
      const HWND h_ov2 = fake_hwnd(0x104);
      const HWND h_dcomp2 = fake_hwnd(0x105);
      const HWND h_badges = fake_hwnd(0x106);
      const HWND h_chrome = fake_hwnd(0x107);
      const HWND h_folder = fake_hwnd(0x108);
      const HWND h_panel1 = fake_hwnd(0x109);
      const HWND h_mirror1 = fake_hwnd(0x10A);
      const HWND h_panel2 = fake_hwnd(0x10B);
      const HWND h_mirror2 = fake_hwnd(0x10C);
      const HWND h_fade = fake_hwnd(0x10D);
      const HWND h_pop_old = fake_hwnd(0x10E);
      const HWND h_pop_new = fake_hwnd(0x10F);
      const HWND h_notif = fake_hwnd(0x110);
      const HWND h_osd = fake_hwnd(0x111);
      const HWND h_run = fake_hwnd(0x112);
      const HWND h_end_primary = fake_hwnd(0x113);
      const HWND h_drag_ghost = fake_hwnd(0x114);
      const HWND h_hidden = fake_hwnd(0x115);

      std::vector<ShellLayerEntry> shuffled = {
          {h_ov1, ShellLayerBand::L6c_OverviewMain, mon1, 0, 1, 1, true},
          {h_badges, ShellLayerBand::L5_OverviewChrome, mon1, sub::kL5ThumbBadges, 0, 2, true},
          {h_panel1, ShellLayerBand::L4b_PanelHost, mon1, 0, 2, 3, true},
          {h_pop_old, ShellLayerBand::L3_InteractivePopover, mon1, sub::kL3Popover, 5, 4, true},
          {h_notif, ShellLayerBand::L2_TransientFeedback, mon1, sub::kL2NotificationBanner, 9, 5, true},
          {h_run, ShellLayerBand::L1_EmergencyModal, mon1, sub::kL1ModalDialog, 4, 6, true},
          {h_mirror2, ShellLayerBand::L4a_PanelMirror, mon2, 0, 10, 7, true},
          {h_dcomp2, ShellLayerBand::L6a_OverviewDComp, mon2, 0, 20, 8, true},
          {h_hidden, ShellLayerBand::L1_EmergencyModal, mon1, 0, 99, 9, false},
          {nullptr, ShellLayerBand::L1_EmergencyModal, mon1, 0, 99, 10, true},
          {h_end_primary, ShellLayerBand::L1_EmergencyModal, mon1, sub::kL1EndSessionPrimary, 3, 11, true},
          {h_osd, ShellLayerBand::L2_TransientFeedback, mon1, sub::kL2Osd, 1, 12, true},
          {h_fade, ShellLayerBand::L3_InteractivePopover, mon1, sub::kL3FadeOverlay, 100, 13, true},
          {h_pop_new, ShellLayerBand::L3_InteractivePopover, mon1, sub::kL3Popover, 12, 14, true},
          {h_mirror1, ShellLayerBand::L4a_PanelMirror, mon1, 0, 2, 15, true},
          {h_panel2, ShellLayerBand::L4b_PanelHost, mon2, 0, 10, 16, true},
          {h_folder, ShellLayerBand::L5_OverviewChrome, mon1, sub::kL5FolderDialog, 0, 17, true},
          {h_chrome, ShellLayerBand::L5_OverviewChrome, mon1, sub::kL5Chrome, 0, 18, true},
          {h_dcomp1, ShellLayerBand::L6a_OverviewDComp, mon1, 0, 1, 19, true},
          {h_live1, ShellLayerBand::L6b_OverviewLiveWallpaper, mon1, 0, 1, 20, true},
          {h_ov2, ShellLayerBand::L6c_OverviewMain, mon2, 0, 20, 21, true},
          {h_drag_ghost, ShellLayerBand::L1_EmergencyModal, mon1, sub::kL1DragGhost, 0, 22, true},
          // Duplicate HWND should be ignored cleanly.
          {h_osd, ShellLayerBand::L6c_OverviewMain, mon1, 0, 0, 23, true},
      };

      const auto sorted = winome::compute_shell_layer_zorder(shuffled);
      const std::vector<HWND> expected = {
          // L1: drag ghost > end-session primary > run-dialog
          h_drag_ghost, h_end_primary, h_run,
          // L2: OSD > notification banner
          h_osd, h_notif,
          // L3: newest popover > older popover > DComp fade overlay
          h_pop_new, h_pop_old, h_fade,
          // L4: monitor 2 (higher seq=10) mirror directly above panel2, then monitor 1
          h_mirror2, h_panel2, h_mirror1, h_panel1,
          // L5: folder > chrome > thumb badges
          h_folder, h_chrome, h_badges,
          // L6: monitor 2 (seq=20) dcomp > overview2, then monitor 1 dcomp > live > overview1
          h_dcomp2, h_ov2, h_dcomp1, h_live1, h_ov1,
      };
      CHECK(sorted.size() == expected.size());
      for (size_t i = 0; i < expected.size() && i < sorted.size(); ++i) {
        CHECK(sorted[i].hwnd == expected[i]);
      }

      // Minimal-op diff: already ordered (even with L0 IME above chain[0]) => 0 ops!
      const HWND h_ime_l0 = fake_hwnd(0x9001);
      std::vector<ShellLayerEntry> small_chain = {
          {h_panel1, ShellLayerBand::L4b_PanelHost, mon1, 0, 1, 1, true},
          {h_dcomp1, ShellLayerBand::L6a_OverviewDComp, mon1, 0, 1, 2, true},
          {h_ov1, ShellLayerBand::L6c_OverviewMain, mon1, 0, 1, 3, true},
      };
      std::vector<ShellLayerCurrentState> intact_states = {
          {h_panel1, true, h_ime_l0},
          {h_dcomp1, true, h_panel1},
          {h_ov1, true, h_dcomp1},
      };
      CHECK(winome::compute_shell_layer_defer_ops(small_chain, intact_states).empty());

      // Prefix intact, only tail drifted & not topmost => 1 op with prepromote=true.
      std::vector<ShellLayerCurrentState> tail_drifted = {
          {h_panel1, true, h_ime_l0},
          {h_dcomp1, true, h_panel1},
          {h_ov1, false, fake_hwnd(0x7777)},
      };
      const auto tail_ops =
          winome::compute_shell_layer_defer_ops(small_chain, tail_drifted);
      CHECK(tail_ops.size() == 1);
      CHECK(tail_ops[0].hwnd == h_ov1 && tail_ops[0].insert_after == h_dcomp1 &&
            tail_ops[0].needs_topmost_prepromote);

      // Inversion (dcomp1 jumped above panel1) => full chain re-anchored from HWND_TOPMOST.
      std::vector<ShellLayerCurrentState> inverted = {
          {h_panel1, true, h_dcomp1},
          {h_dcomp1, true, nullptr},
          {h_ov1, true, h_panel1},
      };
      const auto inv_ops =
          winome::compute_shell_layer_defer_ops(small_chain, inverted);
      CHECK(inv_ops.size() == 3);
      CHECK(inv_ops[0].hwnd == h_panel1 && inv_ops[0].insert_after == HWND_TOPMOST);
      CHECK(inv_ops[1].hwnd == h_dcomp1 && inv_ops[1].insert_after == h_panel1);
      CHECK(inv_ops[2].hwnd == h_ov1 && inv_ops[2].insert_after == h_dcomp1);

      // Foreign tray popup above L4 panel is preserved when no L1..L3 is visible,
      // but overridden to HWND_TOPMOST when an L2 OSD is at chain[0].
      const HWND h_foreign = fake_hwnd(0x8888);
      const auto foreign_ops = winome::compute_shell_layer_defer_ops(
          small_chain, intact_states, h_foreign, false);
      CHECK(foreign_ops.size() == 3);
      CHECK(foreign_ops[0].hwnd == h_panel1 && foreign_ops[0].insert_after == h_foreign);

      std::vector<ShellLayerEntry> with_osd = {
          {h_osd, ShellLayerBand::L2_TransientFeedback, mon1, sub::kL2Osd, 1, 1, true},
          {h_panel1, ShellLayerBand::L4b_PanelHost, mon1, 0, 1, 2, true},
      };
      std::vector<ShellLayerCurrentState> osd_states = {
          {h_osd, false, nullptr},
          {h_panel1, true, h_foreign},
      };
      const auto osd_ops = winome::compute_shell_layer_defer_ops(
          with_osd, osd_states, h_foreign, false);
      CHECK(osd_ops.size() == 2);
      CHECK(osd_ops[0].hwnd == h_osd && osd_ops[0].insert_after == HWND_TOPMOST);

      // Force reassert top re-commits even when internal relative order is intact.
      const auto forced_ops = winome::compute_shell_layer_defer_ops(
          small_chain, intact_states, nullptr, true);
      CHECK(forced_ops.size() == 3);
      CHECK(forced_ops[0].hwnd == h_panel1 && forced_ops[0].insert_after == HWND_TOPMOST);

      // ShellOverlayShowState two-stage uncloak pipeline state machine.
      ShellOverlayShowState st{};
      CHECK(st.phase == ShellOverlayShowPhase::Idle && !st.cloaked);
      const uint64_t g1 = st.begin_show();
      CHECK(st.phase == ShellOverlayShowPhase::CloakedPrepaint && st.cloaked);
      // Stale generation ignored:
      CHECK(!st.on_frame_painted(g1 - 1));
      CHECK(!st.on_geometry_committed(g1 - 1));
      // Need BOTH frame paint AND geometry commit before revealing:
      CHECK(!st.on_frame_painted(g1));
      CHECK(st.on_geometry_committed(g1));
      CHECK(st.complete_reveal(g1));
      CHECK(st.phase == ShellOverlayShowPhase::Revealed && !st.cloaked);
      // Canceling an already-revealed state reports was_cloaked=false:
      CHECK(!st.cancel());
      CHECK(st.phase == ShellOverlayShowPhase::Idle);

      // Fallback timeout reveals even if after-paint never arrived:
      const uint64_t g2 = st.begin_show();
      CHECK(g2 > g1);
      CHECK(st.on_fallback_timeout(g2));
      CHECK(st.complete_reveal(g2));
      CHECK(!st.on_fallback_timeout(g2));

      // Early cancel while cloaked reports was_cloaked=true so caller uncloaks:
      const uint64_t g3 = st.begin_show();
      CHECK(st.cancel());
      CHECK(!st.on_frame_painted(g3));
      CHECK(!st.complete_reveal(g3));
    }

    // 24. Item 63: Secondary-monitor tray activation relocation candidate
    //     picker & Shell_NotifyIconGetRect anchor preservation.
    {
      using winome::LaunchWatchCandidate;
      auto fake_hwnd = [](uintptr_t id) { return reinterpret_cast<HWND>(id); };
      const HWND h_init = fake_hwnd(0x501);
      const HWND h_existing_other = fake_hwnd(0x502);
      const HWND h_existing_app = fake_hwnd(0x503);
      const HWND h_new_other = fake_hwnd(0x504);
      const HWND h_new_app = fake_hwnd(0x505);

      // Case A: Newly surfaced/restored window of preferred PID wins over other new windows.
      std::vector<LaunchWatchCandidate> cands_a = {
          {h_existing_other, 100, true, false},
          {h_new_other, 200, false, true},
          {h_new_app, 300, false, false},
      };
      CHECK(winome::pick_launched_window_candidate(cands_a, h_init, 300, true) ==
            h_new_app);
      // When preferred_pid is unknown (0), newly surfaced foreground wins.
      CHECK(winome::pick_launched_window_candidate(cands_a, h_init, 0, true) ==
            h_new_other);

      // Case B: Existing baseline window of preferred PID raised to foreground
      // (left-click tray icon when app window was behind others on primary monitor).
      std::vector<LaunchWatchCandidate> cands_b = {
          {h_existing_other, 100, true, false},
          {h_existing_app, 300, true, true},
      };
      CHECK(winome::pick_launched_window_candidate(cands_b, h_init, 300, true) ==
            h_existing_app);
      // Right-click (allow_existing_foreground=false) must NOT yank existing window.
      CHECK(winome::pick_launched_window_candidate(cands_b, h_init, 300, false) ==
            nullptr);
      // Unrelated PID taking foreground must NOT be yanked when preferred_pid is known.
      CHECK(winome::pick_launched_window_candidate(cands_b, h_init, 999, true) ==
            nullptr);
      // Already-foreground window before click (hwnd == initial_fg) is not yanked.
      CHECK(winome::pick_launched_window_candidate(cands_b, h_existing_app, 300, true) ==
            nullptr);
      // Unknown PID (UIA fallback) only matches existing foreground when gated by caller.
      CHECK(winome::pick_launched_window_candidate(cands_b, h_init, 0, true, false) ==
            nullptr);
      CHECK(winome::pick_launched_window_candidate(cands_b, h_init, 0, true, true) ==
            h_existing_app);

      // Tray anchor rect preservation (secondary monitor widget rect & y==0 top edge).
      const RECT sec_btn_rc{2500, 0, 2528, 32};
      CHECK(!winome::should_update_tray_anchor_rect(true, sec_btn_rc, 2514, 16));
      CHECK(!winome::should_update_tray_anchor_rect(true, sec_btn_rc, 2514, 0));
      // Click outside previous anchor (e.g. switched monitors) updates anchor even if y==0!
      CHECK(winome::should_update_tray_anchor_rect(true, sec_btn_rc, 1800, 0));
      CHECK(winome::should_update_tray_anchor_rect(false, RECT{}, 0, 12));
      CHECK(!winome::should_update_tray_anchor_rect(false, RECT{}, 0, 0));
    }

    // 25. Item 62 Stage 3: DComp 4-anchor hierarchy, ShellLayerBand contract
    //     verifier (`audit_shell_layer_contract`), and `dev op zorder.snapshot`.
    {
      using winome::DCompRootLayerAnchor;
      using winome::ShellLayerAuditWindow;
      using winome::ShellLayerBand;
      namespace sub = winome::shell_layer_sub;

      const auto anchors = winome::dcomp_root_layer_anchor_order();
      CHECK(anchors.size() == 4);
      CHECK(anchors[0] == DCompRootLayerAnchor::AppGrid);
      CHECK(anchors[1] == DCompRootLayerAnchor::Thumbs);
      CHECK(anchors[2] == DCompRootLayerAnchor::Cards);
      CHECK(anchors[3] == DCompRootLayerAnchor::Chrome);

      auto fake_hwnd = [](uintptr_t id) { return reinterpret_cast<HWND>(id); };
      auto fake_mon = [](uintptr_t id) { return reinterpret_cast<HMONITOR>(id); };
      const HMONITOR m1 = fake_mon(0x2001);
      const HMONITOR m2 = fake_mon(0x2002);

      // Valid full L1..L6c layout across 2 monitors => contract_ok=true, 0 violations.
      std::vector<ShellLayerAuditWindow> valid_obs = {
          {fake_hwnd(0x601), ShellLayerBand::L1_EmergencyModal, m1, sub::kL1ModalDialog, 1, true, 0, "Modal", "Alt+F2"},
          {fake_hwnd(0x602), ShellLayerBand::L2_TransientFeedback, m1, sub::kL2Osd, 1, true, 1, "OSD", ""},
          {fake_hwnd(0x603), ShellLayerBand::L2_TransientFeedback, m1, sub::kL2NotificationBanner, 1, true, 2, "Toast", ""},
          {fake_hwnd(0x604), ShellLayerBand::L3_InteractivePopover, m1, sub::kL3Popover, 1, true, 3, "Pop", ""},
          {fake_hwnd(0x605), ShellLayerBand::L4a_PanelMirror, m1, 0, 1, true, 4, "Mirror", ""},
          {fake_hwnd(0x606), ShellLayerBand::L4b_PanelHost, m1, 0, 1, true, 5, "Panel", ""},
          {fake_hwnd(0x607), ShellLayerBand::L4a_PanelMirror, m2, 0, 1, true, 6, "Mirror2", ""},
          {fake_hwnd(0x608), ShellLayerBand::L4b_PanelHost, m2, 0, 1, true, 7, "Panel2", ""},
          {fake_hwnd(0x609), ShellLayerBand::L5_OverviewChrome, m1, sub::kL5Chrome, 1, true, 8, "Chrome", ""},
          {fake_hwnd(0x60A), ShellLayerBand::L5_OverviewChrome, m1, sub::kL5Icon, 1, true, 9, "L5DComp", ""},
          {fake_hwnd(0x60B), ShellLayerBand::L6a_OverviewDComp, m1, 0, 1, true, 10, "DComp", ""},
          {fake_hwnd(0x60C), ShellLayerBand::L6b_OverviewLiveWallpaper, m1, 0, 1, true, 11, "Live", ""},
          {fake_hwnd(0x60D), ShellLayerBand::L6c_OverviewMain, m1, 0, 1, true, 12, "Ov", ""},
      };
      const auto rep_ok = winome::audit_shell_layer_contract(valid_obs);
      CHECK(rep_ok.contract_ok && rep_ok.violations.empty());
      CHECK(rep_ok.windows.size() == valid_obs.size());

      // Detect band_inversion (L6c Overview above L4b Panel), not_topmost,
      // panel_mirror_below_host, overview_layer_inversion, and sub_order_inversion.
      std::vector<ShellLayerAuditWindow> broken_obs = {
          {fake_hwnd(0x701), ShellLayerBand::L6c_OverviewMain, m1, 0, 1, false, 1, "Ov", ""},
          {fake_hwnd(0x702), ShellLayerBand::L6a_OverviewDComp, m1, 0, 1, true, 2, "DComp", ""},
          {fake_hwnd(0x703), ShellLayerBand::L4b_PanelHost, m1, 0, 1, true, 3, "Panel", ""},
          {fake_hwnd(0x704), ShellLayerBand::L4a_PanelMirror, m1, 0, 1, true, 4, "Mirror", ""},
          {fake_hwnd(0x705), ShellLayerBand::L2_TransientFeedback, m1, sub::kL2NotificationBanner, 1, true, 5, "Toast", ""},
          {fake_hwnd(0x706), ShellLayerBand::L2_TransientFeedback, m1, sub::kL2Osd, 1, true, 6, "OSD", ""},
      };
      const auto rep_bad = winome::audit_shell_layer_contract(broken_obs);
      CHECK(!rep_bad.contract_ok);
      auto has_code = [&](const char* code) {
        for (const auto& v : rep_bad.violations) {
          if (v.code == code)
            return true;
        }
        return false;
      };
      CHECK(has_code("not_topmost"));
      CHECK(has_code("band_inversion"));
      CHECK(has_code("panel_mirror_below_host"));
      CHECK(has_code("overview_layer_inversion"));
      CHECK(has_code("sub_order_inversion"));

      // dev.op zorder.snapshot end-to-end JSON contract check (requires developer_mode).
      const winome::WinomeConfig cfg_before = winome::get_config();
      winome::WinomeConfig cfg_dev = cfg_before;
      cfg_dev.developer_mode = true;
      winome::update_config(cfg_dev);
      winome::DevOpRequest zreq{};
      zreq.op = "zorder.snapshot";
      const std::string zjson =
          winome::dev_channel_exec_op(zreq, 0, false, "", nullptr);
      CHECK(zjson.find("\"ok\":true") != std::string::npos);
      CHECK(zjson.find("\"contract_ok\":true") != std::string::npos);
      CHECK(zjson.find("\"dcomp_anchor_order\":[\"app_grid_layer\",\"thumbs_layer\",\"cards_layer\",\"chrome_layer\"]") !=
            std::string::npos);
      CHECK(winome::dev_channel_help_json().find("zorder.snapshot") !=
            std::string::npos);
      winome::update_config(cfg_before);
    }

    // 26. Item 26: Per-monitor whole-UI fractional DPI scaling, tablet/slate
    //     mode multiplier, popover clamping, portrait App Grid, and one-click
    //     per-monitor Windows display rotation math.
    {
      // Integer DPI (100% / 200%) => residual_scale == 1.0 (zero-transform fast path).
      const auto s100 = winome::compute_monitor_ui_scale(96, 1, false);
      CHECK(std::abs(s100.effective_scale - 1.0) < 1e-4 &&
            std::abs(s100.residual_scale - 1.0) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s100) == 32);

      const auto s200 = winome::compute_monitor_ui_scale(192, 2, false);
      CHECK(std::abs(s200.effective_scale - 2.0) < 1e-4 &&
            std::abs(s200.residual_scale - 1.0) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s200) == 64);

      // Fractional DPI (125% / 150% / 175% / 250%) => exact whole-UI residual scale!
      const auto s125 = winome::compute_monitor_ui_scale(120, 1, false);
      CHECK(std::abs(s125.residual_scale - 1.25) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s125) == 40);

      const auto s150 = winome::compute_monitor_ui_scale(144, 1, false);
      CHECK(std::abs(s150.residual_scale - 1.50) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s150) == 48);

      const auto s175 = winome::compute_monitor_ui_scale(168, 1, false);
      CHECK(std::abs(s175.residual_scale - 1.75) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s175) == 56);

      const auto s250 = winome::compute_monitor_ui_scale(240, 2, false);
      CHECK(std::abs(s250.effective_scale - 2.50) < 1e-4 &&
            std::abs(s250.residual_scale - 1.25) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s250) == 80);

      // Tablet/slate mode applies whole-UI multiplier (1.20x) ONLY when touch
      // digitizer is present AND either explicit Windows TabletMode==1 OR a
      // hardware rotation sensor confirms genuine convertible slate mode
      // (non-convertible laptops/desktops with AR_NOSENSOR + SM_CONVERTIBLESLATEMODE==0
      // must keep exact 1.00x / 1.50x DPI baseline!).
      CHECK(!winome::evaluate_tablet_slate_mode(0, NID_INTEGRATED_TOUCH, true,
                                                false, false));
      CHECK(winome::evaluate_tablet_slate_mode(0, NID_INTEGRATED_TOUCH, true,
                                               false, true));
      CHECK(winome::evaluate_tablet_slate_mode(1, NID_INTEGRATED_TOUCH, true,
                                               true, false));
      CHECK(!winome::evaluate_tablet_slate_mode(1, NID_INTEGRATED_TOUCH, true,
                                                false, true));
      CHECK(!winome::evaluate_tablet_slate_mode(0, 0, true, true, true));
      CHECK(!winome::evaluate_tablet_slate_mode(0, NID_INTEGRATED_TOUCH, false,
                                                true, true));

      const auto s150_tab = winome::compute_monitor_ui_scale(144, 1, true);
      CHECK(std::abs(s150_tab.effective_scale - 1.80) < 1e-4 &&
            std::abs(s150_tab.residual_scale - 1.80) < 1e-4);
      CHECK(winome::compute_fractional_panel_height_px(32, s150_tab) == 58);

      // Popover clamping on narrow portrait display (768x1366).
      const RECT portrait_mon{0, 0, 768, 1366};
      CHECK(winome::classify_monitor_orientation(portrait_mon) ==
            winome::MonitorOrientation::Portrait);
      CHECK(winome::classify_monitor_orientation(RECT{0, 0, 1920, 1080}) ==
            winome::MonitorOrientation::Landscape);
      int cw = 0, ch = 0;
      winome::clamp_popover_size_to_monitor(900, 1400, portrait_mon, 48, 8, &cw, &ch);
      CHECK(cw == 752 && ch == 1302);

      // Portrait & high-DPI scaled App Grid dimensions:
      // - Portrait 1080x1400 => vertical 4x6 (24/page)
      // - Tall square-ish high-DPI portrait band (1536x2048 @ 150% => ~992x827) => 5x4
      // - Wide short high-DPI landscape band (1920x1080 @ 150% => ~1248x370) => 6x3
      // - Standard desktop 1600x900 => 6x4 (24/page)
      const auto pdim = winome::compute_app_grid_dimensions(1080, 1400);
      CHECK(pdim.cols == 4 && pdim.rows == 6 && pdim.page_size == 24);
      const auto hidpi_port = winome::compute_app_grid_dimensions(992, 827);
      CHECK(hidpi_port.cols == 5 && hidpi_port.rows == 4 &&
            hidpi_port.page_size == 20);
      const auto hidpi_land = winome::compute_app_grid_dimensions(1248, 370);
      CHECK(hidpi_land.cols == 6 && hidpi_land.rows == 3 &&
            hidpi_land.page_size == 18);
      const auto ldim = winome::compute_app_grid_dimensions(1600, 900);
      CHECK(ldim.cols == 6 && ldim.rows == 4 && ldim.page_size == 24);

      // One-click per-monitor Windows display rotation math (ChangeDisplaySettingsExW).
      using winome::DisplayRotation;
      CHECK(winome::next_display_rotation_clockwise(DisplayRotation::Deg0) ==
            DisplayRotation::Deg90);
      CHECK(winome::next_display_rotation_clockwise(DisplayRotation::Deg90) ==
            DisplayRotation::Deg180);
      CHECK(winome::next_display_rotation_clockwise(DisplayRotation::Deg180) ==
            DisplayRotation::Deg270);
      CHECK(winome::next_display_rotation_clockwise(DisplayRotation::Deg270) ==
            DisplayRotation::Deg0);

      DWORD rw = 0, rh = 0;
      winome::compute_rotated_display_mode(
          1920, 1080, DisplayRotation::Deg0, DisplayRotation::Deg90, &rw, &rh);
      CHECK(rw == 1080 && rh == 1920);
      winome::compute_rotated_display_mode(
          1920, 1080, DisplayRotation::Deg0, DisplayRotation::Deg180, &rw, &rh);
      CHECK(rw == 1920 && rh == 1080);
      winome::compute_rotated_display_mode(
          1080, 1920, DisplayRotation::Deg90, DisplayRotation::Deg270, &rw, &rh);
      CHECK(rw == 1080 && rh == 1920);
      winome::compute_rotated_display_mode(
          1080, 1920, DisplayRotation::Deg90, DisplayRotation::Deg0, &rw, &rh);
      CHECK(rw == 1920 && rh == 1080);
    }

    // 27. Item 59: 1:1 continuous SwipeTracker physics, velocity-matched
    //     critically-damped spring, reversal-aware 80ms history, asymmetric
    //     App Grid entry guard, rubberband overscroll, and TouchGestureSetting.
    {
      // SwipeEventHistory: 80ms sliding window & reversal truncation.
      winome::SwipeEventHistory hist;
      hist.append(100.0, 0.0);
      hist.append(130.0, 30.0);
      hist.append(160.0, 30.0);
      CHECK(std::abs(hist.calculate_velocity() - 1.0) < 1e-4);
      // Old sample at t=100 trimmed when t=200 arrives (cutoff = 120).
      hist.append(200.0, 40.0);
      CHECK(hist.size() == 3);
      // Mid-gesture reversal: pulling back >=12px drops stale forward samples
      // so cancel velocity immediately reflects the downward abort!
      hist.append(215.0, -18.0);
      hist.append(230.0, -24.0);
      CHECK(hist.calculate_velocity() < -1.0);

      // CriticallyDampedSpring: exact C1 continuity at t=0, smooth settle <= 0.45s.
      {
        winome::CriticallyDampedSpring sp;
        sp.start(0.35, 0.0, -2.5, 24.0, true, 0.0, 2.0);
        CHECK(std::abs(sp.sample(0.0) - 0.35) < 1e-6);
        CHECK(std::abs(sp.velocity(0.0) - (-2.5)) < 1e-5);
        CHECK(sp.sample(0.08) < 0.15 && sp.sample(0.08) >= 0.0);
        CHECK(sp.is_settled(0.30));

        // Upward release at 0.35 snapping back to 0.0 stays C1 continuous
        // (brief gentle deceleration before turning back smoothly).
        sp.start(0.35, 0.0, 1.5, 24.0, true, 0.0, 2.0);
        CHECK(std::abs(sp.sample(0.0) - 0.35) < 1e-6);
        CHECK(std::abs(sp.velocity(0.0) - 1.5) < 1e-5);
        CHECK(sp.sample(0.15) < 0.10);
        CHECK(sp.is_settled(0.35));
      }

      // Asymmetric App Grid guard (1.0 -> 2.0): prevents accidental App Grid entry
      // on light nudges while keeping 1.0 -> 0.0 dismiss effortless.
      {
        winome::SwipeTrackerEngine ag;
        // Light upward flick (p=1.15, v=0.50) => rejected back to 1.0!
        CHECK(ag.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, false, 100.0, true));
        ag.update(130.0, 25.0);
        ag.update(160.0, 20.0);
        const auto res_light = ag.end(165.0, false, false);
        CHECK(res_light.valid && std::abs(res_light.end_progress - 1.0) < 1e-4);

        // Intentional upward flick (p=1.28, v=1.40 >= 0.85) => commits to 2.0!
        CHECK(ag.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, false, 200.0, true));
        ag.update(230.0, 42.0);
        ag.update(260.0, 42.0);
        const auto res_strong = ag.end(265.0, false, false);
        CHECK(res_strong.valid && std::abs(res_strong.end_progress - 2.0) < 1e-4);

        // Slow drag past 58% (p=1.60) => commits to 2.0; at 52% (p=1.52) => snaps back to 1.0.
        CHECK(ag.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, false, 300.0, true));
        ag.update(600.0, 78.0);
        ag.update(900.0, 78.0);
        const auto res_half = ag.end(920.0, false, false);
        CHECK(res_half.valid && std::abs(res_half.end_progress - 1.0) < 1e-4);

        CHECK(ag.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, false, 1000.0, true));
        ag.update(1300.0, 90.0);
        ag.update(1600.0, 90.0);
        const auto res_past = ag.end(1620.0, false, false);
        CHECK(res_past.valid && std::abs(res_past.end_progress - 2.0) < 1e-4);

        // Dismiss downward (1.0 -> 0.0) stays light & responsive (v = -0.6).
        CHECK(ag.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, false, 2000.0, true));
        ag.update(2030.0, -18.0);
        ag.update(2060.0, -18.0);
        const auto res_down = ag.end(2065.0, false, false);
        CHECK(res_down.valid && std::abs(res_down.end_progress - 0.0) < 1e-4);
      }

      // TouchGestureSetting evaluator: missing or non-zero => system gestures ON; 0 => OFF.
      CHECK(winome::evaluate_windows_touch_gesture_setting(false, 0u) == true);
      CHECK(winome::evaluate_windows_touch_gesture_setting(true, 1u) == true);
      CHECK(winome::evaluate_windows_touch_gesture_setting(true, 0u) == false);

      // SwipeAxisLock: holds None below threshold, locks cleanly to dominant axis.
      winome::SwipeAxisLock lock;
      CHECK(lock.feed(6.0, 4.0, 16.0) == winome::SwipeOrientation::None);
      CHECK(lock.feed(14.0, 5.0, 16.0) == winome::SwipeOrientation::Horizontal);
      CHECK(lock.feed(0.0, 80.0, 16.0) == winome::SwipeOrientation::Horizontal);
      lock.reset();
      CHECK(lock.feed(3.0, -20.0, 16.0) == winome::SwipeOrientation::Vertical);

      // Rubberband damping: pass-through inside [lo, hi], asymptotic outside.
      CHECK(std::abs(winome::apply_swipe_rubberband(0.5, 0.0, 2.0, 0.2) - 0.5) < 1e-6);
      const double rb_lo = winome::apply_swipe_rubberband(-0.5, 0.0, 2.0, 0.2);
      CHECK(rb_lo < 0.0 && rb_lo > -0.2);
      const double rb_hi = winome::apply_swipe_rubberband(3.0, 0.0, 2.0, 0.2);
      CHECK(rb_hi > 2.0 && rb_hi < 2.2);

      // SwipeTrackerEngine: slow drag past 50% snaps forward crisply (<= 240ms,
      // even when releasing with tiny positive velocity); < 50% snaps back.
      winome::SwipeTrackerEngine eng;
      CHECK(eng.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, true, 1000.0));
      // Slow pull +180px over 600ms (v = 0.15 < 0.3 threshold) => 1.6 => snaps to 2.0.
      eng.update(1300.0, 90.0);
      eng.update(1600.0, 90.0);
      CHECK(std::abs(eng.progress() - 1.6) < 1e-4);
      const auto res_slow_fwd = eng.end(1620.0, false, false);
      CHECK(res_slow_fwd.valid && std::abs(res_slow_fwd.end_progress - 2.0) < 1e-4);
      CHECK(res_slow_fwd.duration_ms >= 80 && res_slow_fwd.duration_ms <= 240);

      // Tiny positive release velocity (0.04 px/ms) must floor to base velocity
      // instead of inflating settle duration to max.
      CHECK(eng.confirm_swipe(700.0, {0.0, 1.0, 2.0}, 0.0, 0.0, false, 1700.0));
      eng.update(1800.0, 420.0);
      eng.update(1900.0, 4.0);
      const auto res_slow_tiny_v = eng.end(1910.0, false, false);
      CHECK(res_slow_tiny_v.valid &&
            std::abs(res_slow_tiny_v.end_progress - 1.0) < 1e-4 &&
            res_slow_tiny_v.duration_ms <= 190);

      // Slow pull +90px (progress 1.3) => snaps back to 1.0.
      CHECK(eng.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, true, 2000.0));
      eng.update(2400.0, 45.0);
      eng.update(2800.0, 45.0);
      const auto res_slow_back = eng.end(2820.0, false, false);
      CHECK(res_slow_back.valid && std::abs(res_slow_back.end_progress - 1.0) < 1e-4);

      // Fast flick from Desktop (0.0) with allow_long_swipes=false MUST stop at
      // WINDOW_PICKER (1.0) and never overshoot directly into APP_GRID (2.0).
      CHECK(eng.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 0.0, 0.0, false, 2900.0));
      eng.update(2915.0, 120.0);
      eng.update(2930.0, 120.0);
      const auto res_fast_desktop = eng.end(2935.0, false, false);
      CHECK(res_fast_desktop.valid &&
            std::abs(res_fast_desktop.end_progress - 1.0) < 1e-4);

      // Fast flick +60px in 40ms (v = 1.5 px/ms > 0.3) from Picker => commits to 2.0!
      CHECK(eng.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 1.0, 1.0, false, 3000.0));
      eng.update(3020.0, 30.0);
      eng.update(3040.0, 30.0);
      const auto res_flick = eng.end(3045.0, false, false);
      CHECK(res_flick.valid && std::abs(res_flick.end_progress - 2.0) < 1e-4);

      // Cancelled swipe ALWAYS returns cancel_progress regardless of position.
      CHECK(eng.confirm_swipe(300.0, {0.0, 1.0, 2.0}, 0.0, 0.0, true, 4000.0));
      eng.update(4050.0, 240.0);
      const auto res_cancel = eng.end(4060.0, false, true);
      CHECK(res_cancel.valid && std::abs(res_cancel.end_progress - 0.0) < 1e-4);

      // Single-step bounds (!allow_long_swipes): starting at 1.0 clamps to [0.0, 2.0];
      // starting at 0.0 on {0, 1, 2, 3} clamps to [0.0, 1.0].
      CHECK(eng.confirm_swipe(200.0, {0.0, 1.0, 2.0, 3.0}, 0.0, 0.0, false, 5000.0));
      eng.update(5050.0, 500.0);
      CHECK(std::abs(eng.progress() - 1.0) < 1e-4);
      CHECK(eng.visual_progress(0.18) > 1.0 && eng.visual_progress(0.18) < 1.18);
      eng.reset();

      // TouchpadGestureTracker continuous streaming: 3-finger swipe emits
      // Begin -> Update -> End; 4-finger contact mid-swipe emits Cancel.
      winome::TouchpadGestureTracker tp;
      const auto allow_all = winome::TouchpadGestureAllow::from_slide_setting(true, 2u);
      auto make3 = [](float cx, float cy) {
        return std::vector<winome::TouchpadContact>{
            {cx - 0.05f, cy}, {cx, cy}, {cx + 0.05f, cy}};
      };
      auto ev = tp.feed_continuous_frame(make3(0.50f, 0.60f), 100.0, allow_all, false);
      CHECK(ev.phase == winome::TouchpadSwipePhase::None);
      ev = tp.feed_continuous_frame(make3(0.50f, 0.54f), 120.0, allow_all, false);
      CHECK(ev.phase == winome::TouchpadSwipePhase::Begin &&
            ev.orientation == winome::SwipeOrientation::Vertical &&
            ev.delta > 0.0);
      ev = tp.feed_continuous_frame(make3(0.50f, 0.44f), 140.0, allow_all, true);
      CHECK(ev.phase == winome::TouchpadSwipePhase::Update && ev.delta > 0.0);
      ev = tp.feed_continuous_frame({}, 160.0, allow_all, true);
      CHECK(ev.phase == winome::TouchpadSwipePhase::End &&
            ev.orientation == winome::SwipeOrientation::Vertical);

      // 4 fingers joining mid-swipe cancels cleanly for Windows native gesture.
      tp.feed_continuous_frame(make3(0.50f, 0.50f), 200.0, allow_all, true);
      ev = tp.feed_continuous_frame(make3(0.42f, 0.50f), 220.0, allow_all, true);
      CHECK(ev.phase == winome::TouchpadSwipePhase::Begin &&
            ev.orientation == winome::SwipeOrientation::Horizontal);
      std::vector<winome::TouchpadContact> four = make3(0.40f, 0.50f);
      four.push_back({0.60f, 0.50f});
      ev = tp.feed_continuous_frame(four, 230.0, allow_all, true);
      CHECK(ev.phase == winome::TouchpadSwipePhase::Cancel);

      // Rotated Raw HID touchscreen coordinate mapping (DMDO_DEFAULT/90/180/270):
      // On a DMDO_270 portrait touchscreen (1536x2048), increasing native raw_x
      // (0.2 -> 0.8) at constant raw_y=0.5 must map to vertical UP (dy < 0, dx == 0).
      {
        const RECT port_mon{-9, 1080, 1527, 3128};
        const POINT p0 = winome::map_hid_touch_to_screen_pt(
            200, 0, 1000, 500, 0, 1000, port_mon, DMDO_270);
        const POINT p1 = winome::map_hid_touch_to_screen_pt(
            800, 0, 1000, 500, 0, 1000, port_mon, DMDO_270);
        CHECK(p1.x == p0.x && (p1.y - p0.y) < -1000);

        const POINT r90 = winome::map_hid_touch_to_screen_pt(
            1000, 0, 1000, 0, 0, 1000, port_mon, DMDO_90);
        CHECK(r90.x == port_mon.right && r90.y == port_mon.bottom);

        const POINT r180 = winome::map_hid_touch_to_screen_pt(
            0, 0, 1000, 0, 0, 1000, port_mon, DMDO_180);
        CHECK(r180.x == port_mon.right && r180.y == port_mon.bottom);

        const POINT r0 = winome::map_hid_touch_to_screen_pt(
            0, 0, 1000, 0, 0, 1000, port_mon, DMDO_DEFAULT);
        CHECK(r0.x == port_mon.left && r0.y == port_mon.top);
      }

      // 28. Full-screen edge/bezel touch gestures, native edge-popup
      //     classifier, and extended OverviewWindowStamp live-sync checks.
      {
        // Edge-popup classifier: suppresses Start, Search, Widgets, Action/
        // Quick Settings, Overflow, Task View while preserving Cast/Project
        // and regular applications.
        CHECK(winome::is_native_edge_popup_process_or_class(
            L"StartMenuExperienceHost.exe", L"Windows.UI.Core.CoreWindow",
            L"Start"));
        CHECK(winome::is_native_edge_popup_process_or_class(
            L"StartMenuExperienceHost.exe", L"Windows.UI.Core.CoreWindow",
            L"\x5F00\x59CB"));
        CHECK(winome::is_native_edge_popup_process_or_class(
            L"Widgets.exe", L"WinUIDesktopWin32WindowClass", L"Widgets"));
        CHECK(winome::is_native_edge_popup_process_or_class(
            L"SearchHost.exe", L"Windows.UI.Core.CoreWindow", L"Search"));
        CHECK(winome::is_native_edge_popup_process_or_class(
            L"ShellExperienceHost.exe", L"Windows.UI.Core.CoreWindow",
            L"Quick settings"));
        CHECK(winome::is_native_edge_popup_process_or_class(
            L"explorer.exe", L"TopLevelWindowForOverflowXamlIsland", L""));
        CHECK(!winome::is_native_edge_popup_process_or_class(
            L"ShellExperienceHost.exe", L"Windows.UI.Core.CoreWindow",
            L"Project"));
        CHECK(!winome::is_native_edge_popup_process_or_class(
            L"ShellExperienceHost.exe", L"Windows.UI.Core.CoreWindow",
            L"Cast"));
        CHECK(!winome::is_native_edge_popup_process_or_class(
            L"notepad.exe", L"Notepad", L"Untitled - Notepad"));

        // Screen edge zone classification & full-screen desktop/overview swipes.
        const RECT mon{0, 0, 1920, 1080};
        CHECK(winome::classify_screen_edge_zone(POINT{960, 1070}, mon, 32) ==
              winome::ScreenEdgeZone::Bottom);
        CHECK(winome::classify_screen_edge_zone(POINT{960, 10}, mon, 32) ==
              winome::ScreenEdgeZone::Top);
        CHECK(winome::classify_screen_edge_zone(POINT{10, 540}, mon, 32) ==
              winome::ScreenEdgeZone::Left);
        CHECK(winome::classify_screen_edge_zone(POINT{1910, 540}, mon, 32) ==
              winome::ScreenEdgeZone::Right);
        CHECK(winome::classify_screen_edge_zone(POINT{960, 540}, mon, 32) ==
              winome::ScreenEdgeZone::None);

        // Top-left corner inward swipe -> OpenOverview; pure vertical/horizontal
        // drags from top-left or any top/left/right global edge swipe -> None.
        CHECK(winome::is_in_top_left_corner_zone(POINT{18, 18}, mon, 32));
        CHECK(!winome::is_in_top_left_corner_zone(POINT{300, 18}, mon, 32));
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 1, 55.0, 55.0, POINT{12, 12}, mon, 32, 180000, false) ==
              winome::DesktopTouchGestureAction::OpenOverview);
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 55.0, 55.0, POINT{12, 12}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::OpenOverview);
        // Pure downward or pure rightward drag from top-left does not misfire.
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 4.0, 90.0, POINT{12, 12}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 90.0, 4.0, POINT{12, 12}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);
        // Top-edge global pull-down gestures are removed.
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 0.0, 90.0, POINT{960, 12}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 0.0, 90.0, POINT{1800, 12}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);
        // Bottom edge horizontal swipe (on lift) -> workspace switch; upward -> Overview.
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, -90.0, -5.0, POINT{960, 1072}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::WorkspaceNext);
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 90.0, -4.0, POINT{960, 1072}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::WorkspacePrev);
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 0.0, -90.0, POINT{960, 1072}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::OpenOverview);
        // Global left/right edge forward/back swipes are removed -> None.
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 85.0, 5.0, POINT{8, 540}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, -85.0, 5.0, POINT{1912, 540}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);
        // Interior 1-finger swipe never misfires.
        CHECK(winome::resolve_desktop_touchscreen_gesture(
                  1, 0, 120.0, 0.0, POINT{300, 540}, mon, 32, 180000, true) ==
              winome::DesktopTouchGestureAction::None);

        // Overview-open side-edge Back remains; top-edge popovers are removed.
        CHECK(winome::resolve_overview_edge_swipe(
                  POINT{8, 540}, 85.0, 4.0, mon, 32, 180000) ==
              winome::OverviewEdgeSwipeAction::BackOrDismiss);
        CHECK(winome::resolve_overview_edge_swipe(
                  POINT{1912, 540}, -85.0, 4.0, mon, 32, 180000) ==
              winome::OverviewEdgeSwipeAction::BackOrDismiss);
        CHECK(winome::resolve_overview_edge_swipe(
                  POINT{1600, 12}, 2.0, 85.0, mon, 32, 180000) ==
              winome::OverviewEdgeSwipeAction::None);

        // Multi-monitor Overview close activation rule: the foreground closing
        // view MUST claim & activate cross-monitor pending targets BEFORE hiding
        // its HWND so Win32 never reverts focus to the pre-Overview window.
        CHECK(!winome::should_take_pending_activate_on_hide(
            false, true, true, false, false));
        CHECK(winome::should_take_pending_activate_on_hide(
            true, true, false, true, true));
        CHECK(winome::should_take_pending_activate_on_hide(
            true, false, true, true, true));
        CHECK(!winome::should_take_pending_activate_on_hide(
            true, false, false, true, true));
        CHECK(winome::should_take_pending_activate_on_hide(
            true, false, false, false, false));

        // Extended OverviewWindowStamp: detects maximize, frame_style,
        // workspace, and >2px geometry changes for live non-linked monitor sync.
        HWND fake_w = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
        HMONITOR fake_m =
            reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x5678));
        winome::OverviewWindowStamp s1{fake_w, fake_m, false, 0, false,
                                       WS_CAPTION | WS_THICKFRAME, 0,
                                       RECT{100, 100, 900, 700}};
        winome::OverviewWindowStamp s2 = s1;
        s2.frame_rect.right += 2;  // within 2px tolerance -> unchanged
        CHECK(!winome::overview_window_stamps_changed({s1}, {s2}));
        s2.frame_rect.right += 40;  // resized -> changed
        CHECK(winome::overview_window_stamps_changed({s1}, {s2}));
        s2 = s1;
        s2.maximized = true;
        CHECK(winome::overview_window_stamps_changed({s1}, {s2}));
        s2 = s1;
        s2.frame_style = WS_POPUP;  // borderless toggle -> changed
        CHECK(winome::overview_window_stamps_changed({s1}, {s2}));
        s2 = s1;
        s2.workspace = 1;  // workspace move -> changed
        CHECK(winome::overview_window_stamps_changed({s1}, {s2}));
        // Minimized windows ignore offscreen iconic coords.
        winome::OverviewWindowStamp sm1{fake_w, fake_m, true, 0, false, 0, 0,
                                        RECT{-32000, -32000, -31800, -31970}};
        winome::OverviewWindowStamp sm2 = sm1;
        sm2.frame_rect = RECT{-32000, -32000, -31700, -31950};
        CHECK(!winome::overview_window_stamps_changed({sm1}, {sm2}));
      }

      // 29. Timestamp-build one-click dev rebuild helpers & optional Win11
      //     top-center Snap Layouts drag bar preservation + config toggle.
      {
        CHECK(winome::is_timestamp_build_version("20261227-222704"));
        CHECK(winome::is_timestamp_build_version("20261227.222704"));
        CHECK(winome::is_timestamp_build_version(" 20261227-222704 "));
        CHECK(!winome::is_timestamp_build_version("0.6.3"));
        CHECK(!winome::is_timestamp_build_version("1.0.0-rc1"));
        CHECK(!winome::is_timestamp_build_version(""));
        CHECK(!winome::is_timestamp_build_version(nullptr));

        CHECK(winome::infer_dev_build_scheme_from_path(
                  L"E:\\GTK of Windows GNOME\\build\\bin\\winome.exe") == "test");
        CHECK(winome::infer_dev_build_scheme_from_path(
                  L"E:\\GTK of Windows GNOME\\build-release\\bin\\winome.exe") ==
              "release");
        CHECK(winome::infer_dev_build_scheme_from_path(
                  L"E:\\GTK of Windows GNOME\\dist\\WINOME-portable\\winome.exe") ==
              "release");
        CHECK(winome::infer_dev_build_scheme_from_path(
                  L"E:\\GTK of Windows GNOME\\build-debug\\bin\\winome.exe") ==
              "debug");
        CHECK(winome::win_path_to_msys_posix(L"E:\\GTK of Windows GNOME") ==
              L"/e/GTK of Windows GNOME");

        // Win11 Top Snap Layouts bar geometry (collapsed pill, expanded grid,
        // full-width host strip, top slide-in animation, portrait monitor).
        const RECT mon{0, 0, 1920, 1080};
        const RECT snap_pill{860, 0, 1060, 36};
        const RECT snap_expanded{560, 8, 1360, 188};
        const RECT snap_full_width{0, 0, 1920, 220};
        const RECT snap_slide_in{260, -140, 1660, 30};
        const RECT portrait_mon{-9, 1080, 1015, 2445};
        const RECT portrait_snap{-9, 1080, 1015, 1320};
        const RECT max_hover_snap{1400, 80, 1780, 290};
        const RECT hw_osd_bottom{860, 960, 1060, 1016};
        const RECT qs_flyout{1520, 560, 1900, 1020};
        CHECK(winome::is_top_snap_layout_bar_rect(snap_pill, mon));
        CHECK(winome::is_top_snap_layout_bar_rect(snap_expanded, mon));
        CHECK(winome::is_top_snap_layout_bar_rect(snap_full_width, mon));
        CHECK(winome::is_top_snap_layout_bar_rect(snap_slide_in, mon));
        CHECK(winome::is_top_snap_layout_bar_rect(portrait_snap, portrait_mon));
        CHECK(!winome::is_top_snap_layout_bar_rect(hw_osd_bottom, mon));
        CHECK(!winome::is_top_snap_layout_bar_rect(qs_flyout, mon));

        CHECK(winome::should_preserve_xaml_island_rect(snap_pill, mon, true));
        CHECK(winome::should_preserve_xaml_island_rect(snap_expanded, mon, true));
        CHECK(winome::should_preserve_xaml_island_rect(snap_full_width, mon, true));
        CHECK(winome::should_preserve_xaml_island_rect(snap_slide_in, mon, true));
        CHECK(winome::should_preserve_xaml_island_rect(portrait_snap, portrait_mon, true));
        CHECK(winome::should_preserve_xaml_island_rect(max_hover_snap, mon, false));
        CHECK(!winome::should_preserve_xaml_island_rect(snap_pill, mon, false));
        CHECK(!winome::should_preserve_xaml_island_rect(snap_expanded, mon, false));
        CHECK(!winome::should_preserve_xaml_island_rect(snap_full_width, mon, false));
        CHECK(!winome::should_preserve_xaml_island_rect(hw_osd_bottom, mon, true));
        CHECK(!winome::should_preserve_xaml_island_rect(qs_flyout, mon, true));

        // Targeted 5-way XAML island classification:
        CHECK(winome::classify_xaml_island_action(RECT{0, 0, 0, 0}, mon, true, false) ==
              winome::XamlIslandAction::WaitForGeometry);
        CHECK(winome::classify_xaml_island_action(snap_full_width, mon, true, false) ==
              winome::XamlIslandAction::Preserve);
        CHECK(winome::classify_xaml_island_action(snap_full_width, mon, false, false) ==
              winome::XamlIslandAction::SuppressTopSnapBar);
        CHECK(winome::classify_xaml_island_action(hw_osd_bottom, mon, true, true) ==
              winome::XamlIslandAction::SuppressHardwareOsd);
        CHECK(winome::classify_xaml_island_action(qs_flyout, mon, true, false) ==
              winome::XamlIslandAction::SuppressShellFlyout);
        CHECK(winome::classify_xaml_island_action(qs_flyout, mon, true, true) ==
              winome::XamlIslandAction::Preserve);
        CHECK(winome::classify_xaml_island_action(max_hover_snap, mon, false, false) ==
              winome::XamlIslandAction::Preserve);

        // Config round-trip for allow_windows_snap_bar & unified animation policy.
        winome::WinomeConfig cfg;
        CHECK(cfg.allow_windows_snap_bar == true);
        CHECK(cfg.animations_enabled == true);
        CHECK(cfg.animation_speed_percent == 100);
        cfg.allow_windows_snap_bar = false;
        cfg.animations_enabled = false;
        cfg.animation_speed_percent = 200;
        const std::string dumped = winome::serialize_config(cfg, false);
        winome::WinomeConfig parsed;
        CHECK(winome::parse_config(dumped, &parsed));
        CHECK(parsed.allow_windows_snap_bar == false);
        CHECK(parsed.animations_enabled == false);
        CHECK(parsed.animation_speed_percent == 200);
      }

      // 30. Unified AnimPolicy, RetargetableSpring, VBlankSwipeSmoother,
      //     and App Grid touch tile-motion classifier.
      {
        const auto p_off = winome::AnimPolicy::make(false, 100);
        CHECK(p_off.scale_duration_ms(250) == 0u);
        CHECK(p_off.scale_duration_ms_signed(250) == 0);
        CHECK(p_off.scale_spring_max_time_sec() == 0.0);

        const auto p_fast = winome::AnimPolicy::make(true, 200);
        CHECK(p_fast.scale_duration_ms(250) == 125u);
        CHECK(p_fast.scale_spring_omega(18.0) > 35.0);

        const auto p_slow = winome::AnimPolicy::make(true, 50);
        CHECK(p_slow.scale_duration_ms(250) == 500u);
        CHECK(p_slow.scale_spring_omega(18.0) < 10.0);

        // RetargetableSpring: disabled policy snaps immediately.
        winome::RetargetableSpring sp;
        CHECK(!sp.start(0.0, 2.0, 1.5, 1000000, p_off));
        CHECK(!sp.active());
        CHECK(std::fabs(sp.last_value() - 2.0) < 1e-6);

        // Enabled policy: mid-flight retarget inherits exact C1 position & velocity.
        const auto p_norm = winome::AnimPolicy::make(true, 100);
        CHECK(sp.start(0.0, 1.0, 0.0, 1000000, p_norm));
        double v1 = 0.0, vel1 = 0.0;
        CHECK(sp.tick(1060000, &v1, &vel1));  // 60ms in
        CHECK(v1 > 0.15 && v1 < 0.95);
        CHECK(vel1 > 0.5);
        // Retarget onward to workspace 2: starts at v1 with positive inherited velocity.
        CHECK(sp.retarget(2.0, 1060000, p_norm));
        CHECK(std::fabs(sp.last_value() - v1) < 1e-4);
        CHECK(sp.last_velocity() > 0.5);
        double v_end = 0.0;
        CHECK(!sp.tick(1600000, &v_end));  // settled past max_time
        CHECK(std::fabs(v_end - 2.0) < 1e-6);

        // VBlankSwipeSmoother: snaps first frame, smooths updates, ignores noise.
        winome::VBlankSwipeSmoother sm;
        double vis = 0.0;
        CHECK(sm.step(0.50, true, &vis));
        CHECK(std::fabs(vis - 0.50) < 1e-6);
        CHECK(!sm.step(0.5002, false, &vis));  // below deadband
        CHECK(sm.step(0.80, true, &vis));
        CHECK(vis > 0.65 && vis < 0.80);

        // App Grid touch vs mouse tile motion classifier:
        // Mouse drags immediately past threshold.
        CHECK(winome::classify_app_grid_tile_motion(false, true, false, 12.0,
                                                    0.0, 8.0) ==
              winome::AppGridTouchIntent::TileDrag);
        // Touch on multi-page grid BEFORE 280ms long-press -> horizontal PageSwipe!
        CHECK(winome::classify_app_grid_tile_motion(true, true, false, -14.0,
                                                    3.0, 8.0) ==
              winome::AppGridTouchIntent::PageSwipe);
        // Touch vertical brush before long-press -> CancelPress (no accidental drag).
        CHECK(winome::classify_app_grid_tile_motion(true, true, false, 2.0,
                                                    15.0, 8.0) ==
              winome::AppGridTouchIntent::CancelPress);
        // Touch AFTER 280ms long-press armed -> TileDrag!
        CHECK(winome::classify_app_grid_tile_motion(true, true, true, 12.0,
                                                    2.0, 8.0) ==
              winome::AppGridTouchIntent::TileDrag);
        // Touch on single-page grid before long-press -> CancelPress (no swipe pages).
        CHECK(winome::classify_app_grid_tile_motion(true, false, false, 14.0,
                                                    1.0, 8.0) ==
              winome::AppGridTouchIntent::CancelPress);

        // Unified long-press-menu -> drag transition helper:
        CHECK(winome::kLongPressMenuDelayMs >= 300u &&
              winome::kLongPressMenuDelayMs <= 450u);
        CHECK(!winome::should_transition_long_press_menu_to_drag(false, 20.0,
                                                                 0.0, 8.0));
        CHECK(!winome::should_transition_long_press_menu_to_drag(true, 4.0,
                                                                 3.0, 8.0));
        CHECK(winome::should_transition_long_press_menu_to_drag(true, 9.0,
                                                                2.0, 8.0));
      }

      // 31. Rapid touchscreen workspace switch coalescing, brief touch dropout
      //     immunity, and digitizer sub-pixel jitter filtering.
      {
        // A. Workspace VD move queue coalescing: repeated rapid WS 1 <-> 2
        //    switches must collapse to at most 1 latest-destination move per
        //    HWND while preserving other-monitor moves and incoming Z-order.
        std::vector<winome::ws::BatchMoveIntent> existing = {
            {0x101u, 1}, {0x102u, 1}, {0x103u, 0},
        };
        std::vector<winome::ws::BatchMoveIntent> incoming = {
            {0x102u, 0}, {0x101u, 0},
        };
        const auto merged =
            winome::ws::coalesce_batch_move_intents(existing, incoming);
        CHECK(merged.size() == 3);
        // Untouched other-monitor window preserved first, then incoming order.
        CHECK(merged[0].hwnd == 0x103u && merged[0].native_desktop == 0);
        CHECK(merged[1].hwnd == 0x102u && merged[1].native_desktop == 0);
        CHECK(merged[2].hwnd == 0x101u && merged[2].native_desktop == 0);

        // B. RawTouchFrameTracker partial micro-dropout grace (55ms):
        //    2 fingers -> 1 finger missing for 30ms -> 2 fingers back stays 2.
        winome::RawTouchFrameTracker tr;
        CHECK(tr.apply_frame({{1u, POINT{100, 100}}, {2u, POINT{200, 100}}},
                             1000000) == 2);
        CHECK(tr.apply_frame({{1u, POINT{110, 100}}}, 1030000) == 2);
        CHECK(tr.apply_frame({{1u, POINT{120, 100}}, {2u, POINT{220, 100}}},
                             1045000) == 2);
        // Missing >= 60ms expires the dropped finger cleanly.
        CHECK(tr.apply_frame({{1u, POINT{130, 100}}}, 1060000) == 2);
        CHECK(tr.apply_frame({{1u, POINT{140, 100}}}, 1125000) == 1);
        // Empty frame clears immediately at tracker level (Branch A handles
        // full-dropout grace timer).
        CHECK(tr.apply_frame({}, 1135000) == 0);

        // C. Active continuous swipe dropout grace policy (55ms partial / 36ms full).
        CHECK(winome::should_defer_swipe_lift_for_dropout(true, 0));
        CHECK(winome::should_defer_swipe_lift_for_dropout(true, 54000));
        CHECK(!winome::should_defer_swipe_lift_for_dropout(true, 55000));
        CHECK(winome::should_defer_swipe_lift_for_dropout(false, 0));
        CHECK(winome::should_defer_swipe_lift_for_dropout(false, 35000));
        CHECK(!winome::should_defer_swipe_lift_for_dropout(false, 36000));
        CHECK(winome::is_swipe_dropout_recovery_coherent(500.0, 500.0, 560.0,
                                                         540.0));
        CHECK(!winome::is_swipe_dropout_recovery_coherent(500.0, 500.0, 900.0,
                                                          500.0));

        // D. SwipeEventHistory digitizer sub-pixel jitter floor (< 0.35):
        //    tiny opposite-sign sensor noise right before lift must NOT wipe
        //    genuine flick momentum.
        winome::SwipeEventHistory hist;
        hist.append(100.0, 20.0);
        hist.append(110.0, 22.0);
        hist.append(120.0, 24.0);
        hist.append(128.0, -0.2);  // sub-pixel reverse jitter ignored
        const double v = hist.calculate_velocity();
        CHECK(v > 1.5);

        // E. Swipe-open uncloak safety policy (never expose unpainted black
        //    surface when a quick bottom-edge swipe lifts before Frame 0 paint).
        CHECK(winome::resolve_swipe_end_cloak_action(false, false) ==
              winome::SwipeEndCloakAction::NormalUncloaked);
        CHECK(winome::resolve_swipe_end_cloak_action(false, true) ==
              winome::SwipeEndCloakAction::NormalUncloaked);
        CHECK(winome::resolve_swipe_end_cloak_action(true, true) ==
              winome::SwipeEndCloakAction::HideWhileCloaked);
        CHECK(winome::resolve_swipe_end_cloak_action(true, false) ==
              winome::SwipeEndCloakAction::DeferUntilAfterPaint);

        // F. Top-bar launcher button stale-hover cleanup policy:
        CHECK(winome::should_clear_panel_button_hover(false, false, false));
        CHECK(winome::should_clear_panel_button_hover(true, true, false));
        CHECK(winome::should_clear_panel_button_hover(true, false, true));
        CHECK(!winome::should_clear_panel_button_hover(true, false, false));

        // G. Top-bar clock optical vertical centering:
        CHECK(std::fabs(winome::compute_clock_optical_y_offset(
                            26.0f, 19.0f, 3.0f, 12.0f, 1.0f) - 4.0f) < 0.01f);
        const float off_150 = winome::compute_clock_optical_y_offset(
            26.0f, 19.0f, 3.0f, 11.5f, 1.5f);
        CHECK(std::fabs(off_150 * 1.5f - std::round(off_150 * 1.5f)) < 0.01f);
        CHECK(std::fabs(winome::compute_clock_optical_y_offset(
                            26.0f, 19.0f, 12.0f, 10.0f, 1.0f) - 1.0f) < 0.01f);
        CHECK(std::fabs(winome::compute_clock_optical_y_offset(
                            26.0f, 18.0f, 0.0f, 0.0f, 1.0f) - 4.0f) < 0.01f);

        // H. Quick Settings touch-scroll release bounds & GNOME WPA-PSK validation:
        CHECK(winome::is_quick_menu_release_inside(10.0, 12.0, 260, 36));
        CHECK(!winome::is_quick_menu_release_inside(-1.0, 12.0, 260, 36));
        CHECK(!winome::is_quick_menu_release_inside(10.0, 40.0, 260, 36));
        CHECK(!winome::is_quick_menu_release_inside(10.0, 12.0, 0, 36));
        CHECK(!winome::is_valid_wifi_psk(nullptr));
        CHECK(!winome::is_valid_wifi_psk(""));
        CHECK(!winome::is_valid_wifi_psk("1234567"));
        CHECK(winome::is_valid_wifi_psk("12345678"));
        CHECK(winome::is_valid_wifi_psk(std::string(63, 'a').c_str()));
        CHECK(winome::is_valid_wifi_psk(std::string(64, 'A').c_str()));
        CHECK(!winome::is_valid_wifi_psk(std::string(64, 'g').c_str()));
        CHECK(!winome::is_valid_wifi_psk(std::string(65, 'a').c_str()));

        // I. Win32 Tablet Press-and-Hold suppression flags:
        CHECK((winome::kTabletDisableSystemGestures & 0x00000001u) != 0);
        CHECK((winome::kTabletDisableSystemGestures & 0x00010000u) != 0);
        CHECK(winome::kWmTabletQuerySystemGestureStatus == 0x02CCu);

        // J. Multi-monitor fullscreen modal logical sizing at fractional DPI:
        // Monitor at 150% DPI (144 DPI) has GTK4 int scale = floor(144/96) = 1
        // so 1536x2048 must remain 1536x2048 (never halved to 768x1024!).
        {
          int lw = 0, lh = 0;
          winome::compute_fullscreen_gtk_logical_size(
              RECT{-9, 1080, 1527, 3128}, 144, 0, &lw, &lh);
          CHECK(lw == 1536);
          CHECK(lh == 2048);
          winome::compute_fullscreen_gtk_logical_size(
              RECT{0, 0, 1920, 1080}, 96, 0, &lw, &lh);
          CHECK(lw == 1920);
          CHECK(lh == 1080);
          winome::compute_fullscreen_gtk_logical_size(
              RECT{0, 0, 3840, 2160}, 192, 0, &lw, &lh);
          CHECK(lw == 1920);
          CHECK(lh == 1080);
        }

        // K. Live-DWM workspace thumbnail corner mask color & radius:
        {
          const auto active_m = winome::resolve_thumb_pill_corner_mask(
              true, 0x3584E4u, 0x222226u, 6.0, 5.0, 255);
          CHECK(active_m.rgb == 0x3584E4u);
          CHECK(std::abs(active_m.radius_px - 5.0) < 1e-4);
          const auto inactive_m = winome::resolve_thumb_pill_corner_mask(
              false, 0x3584E4u, 0x222226u, 6.0, 5.0, 255);
          CHECK(inactive_m.rgb == 0x222226u);
          CHECK(std::abs(inactive_m.radius_px - 6.0) < 1e-4);
          const auto faded_m = winome::resolve_thumb_pill_corner_mask(
              true, 0x3584E4u, 0x222226u, 6.0, 5.0, 0);
          CHECK(faded_m.rgb == 0x222226u);
          // Folder close dissolves to opacity=0 cleanly by t=0.90 before teardown.
          const RECT dlg_rc{200, 100, 760, 660};
          const auto fc90 = winome::compute_app_folder_zoom_frame(
              0.90, false, true, 120.0, 120.0, 100.0, dlg_rc);
          CHECK(std::abs(fc90.opacity - 0.0) < 1e-4);
          CHECK(std::abs(fc90.src_opacity - 1.0) < 1e-4);
        }
        // K. DComp live-wallpaper card shadow Z-order policy:
        // Live DWM cards composite shadow_root ABOVE clip_visual (over corner
        // spandrel masks) while static cards keep shadow_root BELOW clip_visual.
        CHECK(winome::dcomp_card_shadow_above_clip(true));
        CHECK(!winome::dcomp_card_shadow_above_clip(false));

        // L. Shared low-level utility headers (Item #64):
        // win32-string.h, json-lite.h, cairo-utils.h
        {
          CHECK(winome::wide_to_utf8(static_cast<const wchar_t*>(nullptr)).empty());
          CHECK(winome::wide_to_utf8(L"").empty());
          CHECK(winome::wide_to_utf8(std::wstring()).empty());
          CHECK(winome::utf8_to_wide(static_cast<const char*>(nullptr)).empty());
          CHECK(winome::utf8_to_wide("").empty());
          CHECK(winome::utf8_to_wide(std::string()).empty());

          const std::wstring wsample = L"WINOME \u6982\u89c8 2026";
          const std::string u8 = winome::wide_to_utf8(wsample);
          CHECK(!u8.empty());
          CHECK(winome::utf8_to_wide(u8) == wsample);
          CHECK(winome::wide_to_utf8(wsample.c_str(), 6) == "WINOME");
          CHECK(winome::utf8_to_wide("hello world", 5) == L"hello");

          CHECK(winome::json_escape_raw("a\"b\\c\n\r\t\b\f") ==
                "a\\\"b\\\\c\\n\\r\\t\\b\\f");
          CHECK(winome::json_quote("hi\"\\") == "\"hi\\\"\\\\\"");
          std::string ctrl;
          ctrl.push_back('\x01');
          ctrl.push_back('\x1f');
          CHECK(winome::json_escape_raw(ctrl) == "\\u0001\\u001f");
          std::string buf = "k:";
          winome::append_json_quoted("v\n", &buf);
          CHECK(buf == "k:\"v\\n\"");

          cairo_surface_t* surf =
              cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 20);
          cairo_t* cr = cairo_create(surf);
          winome::cairo_add_rounded_rect(cr, 2.0, 2.0, 28.0, 16.0, 8.0);
          double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
          cairo_path_extents(cr, &x1, &y1, &x2, &y2);
          CHECK(std::fabs(x1 - 2.0) < 0.05 && std::fabs(y1 - 2.0) < 0.05);
          CHECK(std::fabs(x2 - 30.0) < 0.05 && std::fabs(y2 - 18.0) < 0.05);
          cairo_new_path(cr);
          winome::cairo_add_rounded_rect_corners(
              cr, 1.0, 1.0, 20.0, 10.0, 4.0, 0.0, 4.0, 0.0);
          cairo_path_extents(cr, &x1, &y1, &x2, &y2);
          CHECK(std::fabs(x1 - 1.0) < 0.05 && std::fabs(y1 - 1.0) < 0.05);
          CHECK(std::fabs(x2 - 21.0) < 0.05 && std::fabs(y2 - 11.0) < 0.05);
          cairo_destroy(cr);
          cairo_surface_destroy(surf);
        }

        // M. Start Menu & UWP immersive shell window restore policy:
        {
          CHECK(winome::is_uwp_shell_flyout_process(L"StartMenuExperienceHost.exe"));
          CHECK(winome::is_uwp_shell_flyout_process(L"startmenuexperiencehost.exe"));
          CHECK(winome::is_uwp_shell_flyout_process(L"SearchHost.exe"));
          CHECK(winome::is_uwp_shell_flyout_process(L"ShellExperienceHost.exe"));
          CHECK(winome::is_uwp_shell_flyout_process(L"Widgets.exe"));
          CHECK(!winome::is_uwp_shell_flyout_process(L"notepad.exe"));
          CHECK(!winome::is_uwp_shell_flyout_process(nullptr));

          // Start Menu CoreWindow left SW_HIDE while DWM_CLOAKED_SHELL (0x2):
          // silently restore WS_VISIBLE with zero flash.
          const auto p_start_hidden =
              winome::compute_uwp_shell_window_restore_plan(
                  true, true, false, 0x2u, false, 1920, 1032);
          CHECK(!p_start_hidden.clear_app_cloak);
          CHECK(!p_start_hidden.clear_empty_region);
          CHECK(p_start_hidden.restore_ws_visible);

          // Start Menu CoreWindow left DWM_CLOAKED_APP | SHELL (0x3) while visible:
          // clear APP cloak regardless of WS_VISIBLE.
          const auto p_start_cloaked =
              winome::compute_uwp_shell_window_restore_plan(
                  true, true, true, 0x3u, true, 1920, 1032);
          CHECK(p_start_cloaked.clear_app_cloak);
          CHECK(p_start_cloaked.clear_empty_region);
          CHECK(!p_start_cloaked.restore_ws_visible);

          // Never force WS_VISIBLE when DWM_CLOAKED_SHELL (0x2) is NOT set
          // (avoids popping Start Menu open visibly on exit).
          const auto p_uncloaked_hidden =
              winome::compute_uwp_shell_window_restore_plan(
                  true, true, false, 0x1u, false, 1920, 1032);
          CHECK(p_uncloaked_hidden.clear_app_cloak);
          CHECK(!p_uncloaked_hidden.restore_ws_visible);

          // Ignore 1x1 dummy CoreWindow hosts (e.g. Windows Shell Experience Host 1x1).
          const auto p_dummy =
              winome::compute_uwp_shell_window_restore_plan(
                  true, true, false, 0x2u, false, 1, 1);
          CHECK(!p_dummy.restore_ws_visible);

          // Non-shell processes are never touched.
          const auto p_other =
              winome::compute_uwp_shell_window_restore_plan(
                  false, true, false, 0x3u, true, 1920, 1080);
          CHECK(!p_other.clear_app_cloak);
          CHECK(!p_other.clear_empty_region);
          CHECK(!p_other.restore_ws_visible);
        }
      }
    }
  }

  if (g_failures == 0)
    std::printf("ALL WINOME UNIT TESTS PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
