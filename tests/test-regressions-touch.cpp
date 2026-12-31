// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "test-harness.h"
#include "shell-long-press-drag.h"
#include "shell-touch-compat.h"

namespace winome_test {


static void test_regressions_01_to_14() {
  // Regression tests: dual-monitor centered thumbnail shift + zero mini-preview
  // drift, single background-apps Step-3 button escalation, and color-coded
  // tray attention detection.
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

}

static void test_regressions_15_to_22() {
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

}

static void test_regressions_23_to_26() {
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

      // Portrait & high-DPI scaled App Grid dimensions (GNOME defaultGridModes):
      // - 1920x1080 App Grid band (1920x639) => 8x3 (24/page, 96px icons)
      // - Portrait 1080x1400 => vertical 4x6 (24/page, 96px icons)
      // - Tall square-ish high-DPI portrait band (1536x2048 @ 150% => ~992x827) => 5x4 (20/page, full 96px icons!)
      // - Wide high-DPI landscape band (1920x1080 @ 150% => ~1280x426) => 8x3 (24/page, 56px -> 84px phys)
      // - Standard 4:3/tall desktop 1600x900 => 6x4 (24/page, 96px icons)
      const auto fhd_dim = winome::compute_app_grid_dimensions(1920, 639);
      CHECK(fhd_dim.cols == 8 && fhd_dim.rows == 3 && fhd_dim.icon_size == 96 &&
            fhd_dim.page_size == 24);
      const auto pdim = winome::compute_app_grid_dimensions(1080, 1400);
      CHECK(pdim.cols == 4 && pdim.rows == 6 && pdim.icon_size == 96 &&
            pdim.page_size == 24);
      const auto hidpi_port = winome::compute_app_grid_dimensions(992, 827);
      CHECK(hidpi_port.cols == 5 && hidpi_port.rows == 4 &&
            hidpi_port.icon_size == 96 && hidpi_port.page_size == 20);
      const auto hidpi_land = winome::compute_app_grid_dimensions(1280, 426);
      CHECK(hidpi_land.cols == 8 && hidpi_land.rows == 3 &&
            hidpi_land.icon_size == 56 && hidpi_land.page_size == 24);
      const auto ldim = winome::compute_app_grid_dimensions(1600, 900);
      CHECK(ldim.cols == 6 && ldim.rows == 4 && ldim.icon_size == 96 &&
            ldim.page_size == 24);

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

}

static void test_regressions_27_to_29() {
    // 27. Item 59: 1:1 continuous SwipeTracker physics, velocity-matched
    //     critically-damped spring, reversal-aware 80ms history, asymmetric
    //     App Grid entry guard, rubberband overscroll, and TouchGestureSetting.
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

}

static void test_regressions_30_to_31() {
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

        // N. Unified LongPressDragState (Item #65 reusable state machine):
        {
          winome::LongPressDragState lp;
          // Touch press before hold arms cancels accidental drag on travel.
          lp.begin_press(true, false);
          CHECK(!lp.armed && !lp.menu_opened);
          CHECK(lp.classify_motion(true, 4.0, 2.0, 8.0) ==
                winome::LongPressDragDecision::Pending);
          CHECK(lp.classify_motion(true, 10.0, 1.0, 8.0) ==
                winome::LongPressDragDecision::CancelPress);

          // Hold fires -> menu opens -> touch travel now promotes to drag.
          lp.on_menu_opened(1000000);
          CHECK(lp.armed && lp.menu_opened);
          CHECK(lp.classify_motion(true, 10.0, 1.0, 8.0) ==
                winome::LongPressDragDecision::StartDrag);
          // Releasing without dragging cancels press flags but preserves
          // click suppression within kLongPressReleaseSuppressUs (600 ms).
          lp.cancel_press();
          CHECK(!lp.armed && !lp.menu_opened);
          CHECK(lp.should_suppress_click(1300000));
          // One-shot timestamp suppression consumed cleanly.
          CHECK(!lp.should_suppress_click(1350000));

          // Stale suppression timestamp expires after 600 ms.
          lp.on_menu_opened(2000000);
          lp.cancel_press();
          lp.expire_stale_suppress(2600000);
          CHECK(!lp.should_suppress_click(2600001));

          // Promoting menu -> active drag clears menu_opened & timestamp.
          lp.on_menu_opened(3000000);
          lp.consume_for_drag();
          CHECK(!lp.menu_opened);
          CHECK(!lp.should_suppress_click(3100000));

          // Mouse press arms immediately without waiting for hold timer.
          lp.begin_press(false, false);
          CHECK(lp.armed && !lp.menu_opened);
          CHECK(lp.classify_motion(false, 9.0, 0.0, 8.0) ==
                winome::LongPressDragDecision::StartDrag);
        }

        // O. Unified Touch Compatibility Engine (shell-touch-compat.h):
        {
          // Win32 MI_WP_SIGNATURE touch extra-info detection.
          CHECK(winome::is_win32_touch_extra_info_value(0xFF515700UL));
          CHECK(winome::is_win32_touch_extra_info_value(0xFF515780UL));
          CHECK(!winome::is_win32_touch_extra_info_value(0x00000000UL));
          CHECK(!winome::is_win32_touch_extra_info_value(0x12345678UL));

          // 1D Slider coordinate mapping & clamping.
          CHECK(std::fabs(winome::compute_slider_fraction_from_x(9.0, 218.0, 9.0) - 0.0) < 1e-6);
          CHECK(std::fabs(winome::compute_slider_fraction_from_x(109.0, 218.0, 9.0) - 0.5) < 1e-6);
          CHECK(std::fabs(winome::compute_slider_fraction_from_x(209.0, 218.0, 9.0) - 1.0) < 1e-6);
          CHECK(std::fabs(winome::compute_slider_fraction_from_x(-30.0, 218.0, 9.0) - 0.0) < 1e-6);
          CHECK(std::fabs(winome::compute_slider_fraction_from_x(300.0, 218.0, 9.0) - 1.0) < 1e-6);
          CHECK(std::fabs(winome::compute_slider_fraction_from_x(5.0, 10.0, 9.0) - 0.5) < 1e-6);

          // Swipe-to-step (Calendar month swipe): pending below threshold,
          // yields cross-axis, left -> StepNext, right -> StepPrev.
          CHECK(winome::classify_touch_swipe_step(
                    6.0, 2.0, winome::TouchSwipeAxis::Horizontal) ==
                winome::TouchSwipeStepResult::Pending);
          CHECK(winome::classify_touch_swipe_step(
                    4.0, 28.0, winome::TouchSwipeAxis::Horizontal) ==
                winome::TouchSwipeStepResult::YieldOtherAxis);
          CHECK(winome::classify_touch_swipe_step(
                    -45.0, 6.0, winome::TouchSwipeAxis::Horizontal) ==
                winome::TouchSwipeStepResult::StepNext);
          CHECK(winome::classify_touch_swipe_step(
                    45.0, -5.0, winome::TouchSwipeAxis::Horizontal) ==
                winome::TouchSwipeStepResult::StepPrev);

          // Notification swipe-to-dismiss axis lock, opacity fade & commit.
          CHECK(winome::classify_touch_swipe_dismiss(4.0, 3.0) ==
                winome::TouchSwipeDismissDecision::Pending);
          CHECK(winome::classify_touch_swipe_dismiss(5.0, 22.0) ==
                winome::TouchSwipeDismissDecision::YieldVertical);
          CHECK(winome::classify_touch_swipe_dismiss(20.0, 4.0) ==
                winome::TouchSwipeDismissDecision::ActiveDrag);
          CHECK(std::fabs(winome::compute_touch_swipe_dismiss_opacity(0.0, 320.0) - 1.0) < 1e-6);
          CHECK(winome::compute_touch_swipe_dismiss_opacity(140.0, 320.0) < 0.65);
          CHECK(std::fabs(winome::compute_touch_swipe_dismiss_opacity(900.0, 320.0) - 0.15) < 1e-6);
          // Distance commit (>= 34% width / >= 96px) vs snapback.
          CHECK(!winome::should_commit_touch_swipe_dismiss(50.0, 100.0, 320.0));
          CHECK(winome::should_commit_touch_swipe_dismiss(120.0, 0.0, 320.0));
          CHECK(winome::should_commit_touch_swipe_dismiss(-120.0, 0.0, 320.0));
          // Fast flick commit in matching direction; reverse flick cancels.
          CHECK(winome::should_commit_touch_swipe_dismiss(45.0, 800.0, 320.0));
          CHECK(!winome::should_commit_touch_swipe_dismiss(45.0, -800.0, 320.0));

          // Scroll-safe tap release guard.
          CHECK(winome::is_touch_safe_tap_release(50.0, 20.0, 54.0, 23.0, 300, 80));
          CHECK(!winome::is_touch_safe_tap_release(50.0, 20.0, 50.0, 45.0, 300, 80));
          CHECK(!winome::is_touch_safe_tap_release(50.0, 20.0, -2.0, 20.0, 300, 80));
        }
      }
}

void run_regression_and_touch_tests() {
  test_regressions_01_to_14();
  test_regressions_15_to_22();
  test_regressions_23_to_26();
  test_regressions_27_to_29();
  test_regressions_30_to_31();
}

}  // namespace winome_test
