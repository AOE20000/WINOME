// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Standalone zero-shell-coupling probe executable linked ONLY against
// `libwinome-fonts` (+ GTK4/Pango/Fontconfig) to prove independent Stage 3/4
// UI processes support both Windows native typography (default) and GNOME 48+
// Adwaita Sans (opt-in) with live switching and shared cache without crawling
// C:\Windows\Fonts.

#include "winome-fonts.h"

#include <pango/pango.h>
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

std::string wide_to_utf8(const wchar_t* w) {
  if (w == nullptr || w[0] == L'\0')
    return {};
  const int need =
      WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (need <= 1)
    return {};
  std::string out(static_cast<size_t>(need - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
  return out;
}

bool verify_glyphs(PangoFontMap* fmap) {
  PangoContext* ctx = pango_font_map_create_context(fmap);
  if (ctx == nullptr)
    return false;
  const char* const kProbes[][2] = {
      {"Cantarell, Sans 11", "Activities 概览 繁體中文 設定 Quick Settings 12:34"},
      {"Adwaita Sans 11", "Files 文件管理器 Settings 系统设置 2026"},
      {"monospace 10", "C:\\Users\\winome\\config.json 0xDEADBEEF 中文"},
  };
  for (const auto& probe : kProbes) {
    PangoLayout* layout = pango_layout_new(ctx);
    PangoFontDescription* desc = pango_font_description_from_string(probe[0]);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, probe[1], -1);
    const int unknown = pango_layout_get_unknown_glyphs_count(layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
    if (unknown != 0) {
      std::fprintf(stderr, "font-probe: unknown glyphs=%d for font='%s'\n",
                   unknown, probe[0]);
      g_object_unref(ctx);
      return false;
    }
  }
  g_object_unref(ctx);
  return true;
}

}  // namespace

int main() {
  winome::fonts::FontInitOptions opts;
  bool test_both = true;
  int wargc = 0;
  if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc)) {
    for (int i = 1; i < wargc; ++i) {
      if (std::wcscmp(wargv[i], L"--data-dir") == 0 && i + 1 < wargc) {
        opts.data_dir_override = wide_to_utf8(wargv[++i]);
      } else if (std::wcscmp(wargv[i], L"--profile") == 0 && i + 1 < wargc) {
        opts.profile = winome::fonts::parse_font_profile(wide_to_utf8(wargv[++i]));
        test_both = false;
      }
    }
    LocalFree(wargv);
  }

  PangoFontMap* fmap = winome::fonts::init_isolated_font_map(opts);
  const winome::fonts::FontInitStats st = winome::fonts::get_stats();
  if (fmap == nullptr || !st.initialized || !st.isolated_mode) {
    std::fprintf(stderr, "font-probe: failed to initialize isolated font map\n");
    return 1;
  }
  if (opts.profile == winome::fonts::FontProfile::Adwaita &&
      st.bundled_files_loaded != 2) {
    std::fprintf(stderr,
                 "font-probe: expected 2 bundled Adwaita Sans files, got %d\n",
                 st.bundled_files_loaded);
    return 2;
  }
  if (opts.profile == winome::fonts::FontProfile::System &&
      st.bundled_files_loaded != 0) {
    std::fprintf(stderr,
                 "font-probe: system profile must not load bundled fonts (%d)\n",
                 st.bundled_files_loaded);
    return 2;
  }
  if (st.fontset_entries <= 0 || st.fontset_entries > 64) {
    std::fprintf(stderr, "font-probe: unexpected fontset_entries=%d\n",
                 st.fontset_entries);
    return 3;
  }
  if (!verify_glyphs(fmap))
    return 5;

  // Verify live switching to GNOME 48+ Adwaita Sans and back when running the
  // default standalone check.
  if (test_both) {
    if (!winome::fonts::set_font_profile(winome::fonts::FontProfile::Adwaita)) {
      std::fprintf(stderr, "font-probe: live switch to adwaita failed\n");
      return 6;
    }
    const winome::fonts::FontInitStats adw = winome::fonts::get_stats();
    if (!adw.isolated_mode || adw.bundled_files_loaded != 2 ||
        adw.fontset_entries <= 0 || adw.fontset_entries > 64 ||
        !verify_glyphs(fmap)) {
      std::fprintf(stderr,
                   "font-probe: adwaita profile invalid (bundled=%d entries=%d)\n",
                   adw.bundled_files_loaded, adw.fontset_entries);
      return 7;
    }
    if (!winome::fonts::set_font_profile(winome::fonts::FontProfile::System)) {
      std::fprintf(stderr, "font-probe: live switch back to system failed\n");
      return 8;
    }
  }

  const winome::fonts::FontInitStats fin = winome::fonts::get_stats();
  std::printf(
      "{\"ok\":true,\"profile\":\"%s\",\"isolated\":%s,\"bundled\":%d,"
      "\"fallback\":%d,\"total\":%d,\"entries\":%d,\"init_ms\":%.2f,"
      "\"fonts_dir\":\"%s\"}\n",
      winome::fonts::font_profile_name(fin.profile),
      fin.isolated_mode ? "true" : "false", fin.bundled_files_loaded,
      fin.system_fallback_files_loaded, fin.total_files_loaded,
      fin.fontset_entries, fin.init_ms, fin.fonts_dir.c_str());
  return 0;
}
