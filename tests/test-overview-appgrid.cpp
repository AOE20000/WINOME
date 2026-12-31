// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "test-harness.h"

namespace winome_test {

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

  // 2. compute_app_grid_dimensions across GNOME defaultGridModes (8x3, 6x4, 4x6, 3x8).
  auto d_fhd = winome::compute_app_grid_dimensions(1920, 639);
  CHECK(d_fhd.cols == 8 && d_fhd.rows == 3 && d_fhd.icon_size == 96 &&
        d_fhd.page_size == 24);

  auto d_xl = winome::compute_app_grid_dimensions(1320, 920);
  CHECK(d_xl.cols == 6 && d_xl.rows == 4 && d_xl.icon_size == 96 &&
        d_xl.page_size == 24);

  auto d_md = winome::compute_app_grid_dimensions(1320, 670);
  CHECK(d_md.cols == 6 && d_md.rows == 4 && d_md.icon_size == 80 &&
        d_md.page_size == 24);

  auto d_mid = winome::compute_app_grid_dimensions(1000, 560);
  CHECK(d_mid.cols == 6 && d_mid.rows == 4 && d_mid.icon_size == 56 &&
        d_mid.page_size == 24);

  auto d_port = winome::compute_app_grid_dimensions(500, 760);
  CHECK(d_port.cols == 3 && d_port.rows == 4 && d_port.icon_size == 64 &&
        d_port.page_size == 12);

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
  CHECK(d_sm.rows == 3 && d_sm.icon_size >= 40 && d_sm.page_size >= 12);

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

  // Dynamic running-app order stability (must NOT reshuffle on Z-order focus switch).
  {
    std::vector<std::string> stable;
    const std::unordered_set<std::string> no_pins;

    // Initial discovery: [A, B, C]
    auto idx0 = winome::stabilize_dash_running_order(
        &stable, {"app-a", "app-b", "app-c"}, no_pins, true);
    CHECK((idx0 == std::vector<size_t>{0, 1, 2}));
    CHECK((stable == std::vector<std::string>{"app-a", "app-b", "app-c"}));

    // Focus switches from A -> C -> B (EnumWindows Z-order becomes [B, C, A]):
    // Dash order MUST stay [A, B, C] (indices 2, 0, 1 into [B, C, A]).
    auto idx1 = winome::stabilize_dash_running_order(
        &stable, {"app-b", "app-c", "app-a"}, no_pins, true);
    CHECK((idx1 == std::vector<size_t>{2, 0, 1}));
    CHECK((stable == std::vector<std::string>{"app-a", "app-b", "app-c"}));

    // Launch new app D (becomes topmost in Z-order: [D, B, C, A]):
    // D appends at the right end -> [A, B, C, D] (indices 3, 1, 2, 0).
    auto idx2 = winome::stabilize_dash_running_order(
        &stable, {"app-d", "app-b", "app-c", "app-a"}, no_pins, true);
    CHECK((idx2 == std::vector<size_t>{3, 1, 2, 0}));
    CHECK((stable == std::vector<std::string>{"app-a", "app-b", "app-c", "app-d"}));

    // Close app B (Z-order: [C, D, A]): removes B in place -> [A, C, D].
    auto idx3 = winome::stabilize_dash_running_order(
        &stable, {"app-c", "app-d", "app-a"}, no_pins, true);
    CHECK((idx3 == std::vector<size_t>{2, 0, 1}));
    CHECK((stable == std::vector<std::string>{"app-a", "app-c", "app-d"}));

    // Pin app A: removes A from stable_order; later unpinning A appends A to right end.
    const std::unordered_set<std::string> pin_a = {"app-a"};
    auto idx4 = winome::stabilize_dash_running_order(
        &stable, {"app-d", "app-c"}, pin_a, true);
    CHECK((idx4 == std::vector<size_t>{1, 0}));
    CHECK((stable == std::vector<std::string>{"app-c", "app-d"}));

    auto idx5 = winome::stabilize_dash_running_order(
        &stable, {"app-a", "app-d", "app-c"}, no_pins, true);
    CHECK((idx5 == std::vector<size_t>{2, 1, 0}));
    CHECK((stable == std::vector<std::string>{"app-c", "app-d", "app-a"}));

    // Workspace-isolated mode (prune_absent == false): switching to WS 2 ([E])
    // and back to WS 1 ([A, C, D]) preserves WS 1's exact relative order [C, D, A].
    auto idx_ws2 = winome::stabilize_dash_running_order(
        &stable, {"app-e"}, no_pins, false);
    CHECK((idx_ws2 == std::vector<size_t>{0}));
    auto idx_ws1_back = winome::stabilize_dash_running_order(
        &stable, {"app-a", "app-d", "app-c"}, no_pins, false);
    CHECK((idx_ws1_back == std::vector<size_t>{2, 1, 0}));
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
  // 1. Mode sanitization ("off" disables DWM live wallpaper; everything else,
  //    including legacy "snapshot", maps to "live").
  CHECK(winome::sanitize_live_wallpaper_mode("live") == "live");
  CHECK(winome::sanitize_live_wallpaper_mode("snapshot") == "live");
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
}


static void test_overview_inline_helpers() {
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

  // Item 66: Smart folder naming, between-pill workspace insertion, and
  // GNOME Super+Alt+Left/Right shortcut classification.
  {
    winome::AppEntry a{};
    a.id = "chrome";
    a.name = "Google Chrome";
    a.name_lower = "google chrome";
    a.target_lower = "chrome.exe";
    winome::AppEntry b{};
    b.id = "firefox";
    b.name = "Firefox";
    b.name_lower = "firefox";
    b.target_lower = "firefox.exe";
    CHECK(winome::suggest_app_folder_category_key(a) == "Internet");
    CHECK(winome::suggest_app_folder_name(a, b) == "Internet");

    // Shared non-generic Start Menu folder name beats category fallback.
    a.folder_name = "JetBrains";
    b.folder_name = "JetBrains";
    CHECK(winome::suggest_app_folder_name(a, b) == "JetBrains");

    // Unrelated apps fall back cleanly to caller fallback name.
    winome::AppEntry c{};
    c.id = "steam";
    c.name_lower = "steam";
    c.target_lower = "steam.exe";
    a.folder_name.clear();
    CHECK(winome::suggest_app_folder_name(a, c, "Unnamed Folder") ==
          "Unnamed Folder");

    // IndependentWorkspaceModel::insert_workspace inserts in the middle and
    // shifts windows & active workspace indices >= insert_index up by 1.
    winome::ws::IndependentWorkspaceModel model;
    constexpr uintptr_t kMon = 1;
    model.create_workspace(kMon);  // count becomes 3 (0, 1, 2)
    model.move_window(100, kMon, 0, 1);
    model.move_window(200, kMon, 1, 1);
    model.switch_monitor(kMon, 1);
    const int inserted = model.insert_workspace(kMon, 1);
    CHECK(inserted == 1);
    CHECK(model.state_for(kMon).count >= 4);
    CHECK(model.state_for(kMon).active == 2);
    CHECK(model.window_workspace(100, kMon) == 0);
    CHECK(model.window_workspace(200, kMon) == 2);

    // Super+Alt+Left/Right (+ optional Shift) maps to WorkspacePrev/Next.
    CHECK(winome::classify_win_key_combo(VK_LEFT, false, false, false, true,
                                         false) ==
          winome::WinKeyComboAction::WorkspacePrev);
    CHECK(winome::classify_win_key_combo(VK_RIGHT, false, false, true, true,
                                         false) ==
          winome::WinKeyComboAction::WorkspaceNext);
  }

}

void run_overview_and_appgrid_tests() {
  test_overview_layout_geometry();
  test_app_index_and_lru_cache();
  test_app_grid_pagination();
  test_app_grid_independent_layout_and_dnd();
  test_app_grid_and_running_window_matching();
  test_dash_favorites_and_thumbs_summary();
  test_start_menu_pinned_layout_and_folder_sync();
  test_overview_window_blacklist();
  test_overview_search_helpers();
  test_live_wallpaper_helpers();
  test_overview_inline_helpers();
}

}  // namespace winome_test
