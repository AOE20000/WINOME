// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Deterministic mock child-process plugin used by winome-tests.

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::setvbuf(stderr, nullptr, _IONBF, 0);

  const std::string mode = (argc > 1) ? argv[1] : "normal";
  if (mode == "crash") {
    std::fprintf(stderr, "mock crashing intentionally\n");
    Sleep(25);
    return 42;
  }

  if (mode == "slots") {
    std::printf("{\"type\":\"ready\"}\n");
    std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"slots demo booted\"}\n");
    std::printf(
        "{\"type\":\"ui.slot.upsert\",\"slot\":\"quick_settings.footer\","
        "\"item_id\":\"card1\",\"order\":1,\"title\":\"Demo Card\","
        "\"widgets\":[{\"id\":\"sw1\",\"type\":\"switch_row\",\"title\":\"Boost\","
        "\"subtitle\":\"Extra power\",\"icon\":\"weather-storm-symbolic\",\"value_bool\":true},"
        "{\"id\":\"sl1\",\"type\":\"slider_row\",\"title\":\"Intensity\","
        "\"value_num\":50,\"min_val\":0,\"max_val\":100,\"step\":5}]}\n");
    std::printf(
        "{\"type\":\"ui.slot.upsert\",\"slot\":\"settings.group:desktop\","
        "\"item_id\":\"ext_grp\",\"title\":\"Demo Extension\","
        "\"widgets\":[{\"id\":\"cb1\",\"type\":\"combo_row\",\"title\":\"Preset\","
        "\"options\":[\"Low\",\"Balanced\",\"High\"],\"selected_index\":1}]}\n");
    std::printf(
        "{\"type\":\"ui.slot.upsert\",\"slot\":\"settings.prefs\","
        "\"item_id\":\"prefs\",\"title\":\"Preferences\","
        "\"widgets\":[{\"id\":\"ent1\",\"type\":\"entry_row\",\"title\":\"API Key\","
        "\"value_str\":\"abc\"}]}\n");
    std::printf(
        "{\"type\":\"search.upsert\",\"item_id\":\"s1\",\"title\":\"Demo Quick Action\","
        "\"subtitle\":\"Provided by slots plugin\",\"icon\":\"starred-symbolic\","
        "\"keywords\":\"demo boost action\",\"priority\":10}\n");
    std::printf(
        "{\"type\":\"context_menu.upsert\",\"slot\":\"dash.context_menu\","
        "\"item_id\":\"ctx1\",\"title\":\"Inspect App\",\"icon\":\"edit-find-symbolic\","
        "\"app_filter\":\"code\"}\n");
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), stdin) != nullptr) {
      const std::string line(buf);
      if (line.find("\"shutdown\"") != std::string::npos)
        return 0;
      if (line.find("\"ui.event\"") != std::string::npos &&
          line.find("\"sw1\"") != std::string::npos) {
        std::printf(
            "{\"type\":\"ui.slot.upsert\",\"slot\":\"quick_settings.footer\","
            "\"item_id\":\"card1\",\"order\":1,\"title\":\"Demo Card\","
            "\"widgets\":[{\"id\":\"sw1\",\"type\":\"switch_row\",\"title\":\"Boost\","
            "\"subtitle\":\"Updated\",\"value_bool\":false}]}\n");
      } else if (line.find("\"search.activate\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"search activated\"}\n");
      } else if (line.find("\"context_menu.activate\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"context activated\"}\n");
      }
    }
    return 0;
  }

  if (mode == "devbridge") {
    std::printf("{\"type\":\"ready\"}\n");
    std::printf("{\"type\":\"query\",\"req_id\":\"q1\",\"topic\":\"shell.context\"}\n");
    // Try dev.style.upsert immediately (denied before dev_allow, allowed after).
    std::printf(
        "{\"type\":\"dev.style.upsert\",\"req_id\":\"s0\",\"id\":\"bg\","
        "\"css\":\"#overviewGroup { background-color: #111118; }\"}\n");
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), stdin) != nullptr) {
      const std::string line(buf);
      if (line.find("\"shutdown\"") != std::string::npos)
        return 0;
      if (line.find("\"dev.permission_changed\"") != std::string::npos &&
          line.find("\"dev_allowed\":true") != std::string::npos) {
        std::printf(
            "{\"type\":\"dev.style.upsert\",\"req_id\":\"s1\",\"id\":\"bg\","
            "\"css\":\"#overviewGroup { background-color: #12141c; }\"}\n");
        std::printf(
            "{\"type\":\"dev.module.save\",\"req_id\":\"m1\",\"id\":\"bound-blur\","
            "\"name\":\"Bound Blur\",\"trigger\":\"manual\","
            "\"commands\":[\"gtk.css layer=blur css=\\\"#overviewGroup{background:#101218;}\\\"\"]}\n");
        std::printf(
            "{\"type\":\"dev.module.run\",\"req_id\":\"m2\",\"module_id\":\"bound-blur\"}\n");
      } else if (line.find("\"overview.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw overview.changed\"}\n");
      } else if (line.find("\"theme.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw theme.changed\"}\n");
      } else if (line.find("\"fullscreen.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw fullscreen.changed\"}\n");
      } else if (line.find("\"session.lock\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw session.lock\"}\n");
      } else if (line.find("\"foreground.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw foreground.changed\"}\n");
      } else if (line.find("\"power.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw power.changed\"}\n");
      } else if (line.find("\"network.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw network.changed\"}\n");
      } else if (line.find("\"media.changed\"") != std::string::npos) {
        std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"saw media.changed\"}\n");
      }
    }
    return 0;
  }

  std::printf("{\"type\":\"ready\"}\n");
  std::printf("{\"type\":\"log\",\"level\":\"info\",\"message\":\"mock booted\"}\n");
  std::fprintf(stderr, "mock stderr hello\n");
  std::printf(
      "{\"type\":\"topbar.upsert\",\"slot\":\"cpu\","
      "\"icon\":\"utilities-system-monitor-symbolic\","
      "\"text\":\"42%%\\u4e2d\",\"tooltip\":\"CPU\"}\n");
  std::printf(
      "{\"type\":\"quicksettings.upsert\",\"slot\":\"turbo\","
      "\"icon\":\"power-profile-performance-symbolic\","
      "\"title\":\"Turbo\",\"subtitle\":\"On\",\"active\":true}\n");
  // Deliberately attempt notify without capability in unit test manifest.
  std::printf(
      "{\"type\":\"notify\",\"title\":\"Denied\",\"body\":\"Unauthorized\"}\n");

  char buf[4096];
  while (std::fgets(buf, sizeof(buf), stdin) != nullptr) {
    const std::string line(buf);
    if (line.find("\"shutdown\"") != std::string::npos) {
      return 0;
    }
    if (line.find("\"ping\"") != std::string::npos) {
      std::printf("{\"type\":\"pong\"}\n");
    } else if (line.find("\"topbar.click\"") != std::string::npos) {
      std::printf(
          "{\"type\":\"topbar.upsert\",\"slot\":\"cpu\","
          "\"icon\":\"utilities-system-monitor-symbolic\","
          "\"text\":\"CLICKED\",\"tooltip\":\"Clicked\"}\n");
    } else if (line.find("\"quicksettings.toggle\"") != std::string::npos) {
      std::printf(
          "{\"type\":\"quicksettings.upsert\",\"slot\":\"turbo\","
          "\"icon\":\"power-profile-performance-symbolic\","
          "\"title\":\"Turbo\",\"subtitle\":\"Off\",\"active\":false}\n");
    } else if (line.find("\"desktop.changed\"") != std::string::npos) {
      std::fprintf(stderr, "mock saw desktop.changed\n");
    }
  }
  return 0;
}
