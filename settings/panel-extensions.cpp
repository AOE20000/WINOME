// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native GNOME Extensions Manager panel (`extensions`) for winome-settings.exe
// (P5-5). Clean-room GPL-2.0-only implementation powered by libadwaita 1.10.

#include "panel-extensions.h"

#include "host-utils.h"
#include "plugin-ui-adw.h"
#include "shell-client.h"

#include <adwaita.h>
#include <shellapi.h>
#include <windows.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace winome::settings {

namespace {

namespace fs = std::filesystem;

std::wstring utf8_to_wide_ext(const std::string& s) {
  if (s.empty())
    return {};
  const int n = MultiByteToWideChar(
      CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                      out.data(), n);
  return out;
}

bool is_safe_ext_id(const std::string& id) {
  if (id.empty() || id.size() > 64)
    return false;
  if (id == "." || id == ".." || id.find("..") != std::string::npos)
    return false;
  for (unsigned char c : id) {
    if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-'))
      return false;
  }
  return true;
}

std::string extract_manifest_id(const std::string& raw) {
  const size_t k = raw.find("\"id\"");
  if (k == std::string::npos)
    return {};
  size_t c = raw.find(':', k + 4);
  if (c == std::string::npos)
    return {};
  ++c;
  while (c < raw.size() && std::isspace(static_cast<unsigned char>(raw[c])))
    ++c;
  if (c >= raw.size() || raw[c] != '"')
    return {};
  ++c;
  std::string out;
  while (c < raw.size() && raw[c] != '"') {
    if (raw[c] == '\\' && c + 1 < raw.size())
      ++c;
    out.push_back(raw[c++]);
  }
  return out;
}

std::string read_file_str(const fs::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs)
    return {};
  std::string data((std::istreambuf_iterator<char>(ifs)),
                   std::istreambuf_iterator<char>());
  return data;
}

// Safely extracts a standard ZIP archive (store=0 or deflate=8) into @dest_dir
// using zlib, strictly guarding against Zip-Slip path traversal and oversized
// archives.
bool extract_zip_safely(const fs::path& zip_path,
                        const fs::path& dest_dir,
                        std::string* out_err) {
  std::ifstream ifs(zip_path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    if (out_err) *out_err = "cannot open zip archive";
    return false;
  }
  const std::streamsize sz = ifs.tellg();
  if (sz < 22 || sz > 64 * 1024 * 1024) {
    if (out_err) *out_err = "zip archive size out of bounds";
    return false;
  }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  ifs.seekg(0, std::ios::beg);
  if (!ifs.read(reinterpret_cast<char*>(buf.data()), sz)) {
    if (out_err) *out_err = "failed reading zip archive";
    return false;
  }

  auto rd16 = [&](size_t off) -> uint16_t {
    return static_cast<uint16_t>(buf[off] | (buf[off + 1] << 8));
  };
  auto rd32 = [&](size_t off) -> uint32_t {
    return static_cast<uint32_t>(buf[off]) |
           (static_cast<uint32_t>(buf[off + 1]) << 8) |
           (static_cast<uint32_t>(buf[off + 2]) << 16) |
           (static_cast<uint32_t>(buf[off + 3]) << 24);
  };

  // Locate End of Central Directory (EOCD) signature 0x06054b50.
  size_t eocd = std::string::npos;
  const size_t min_off =
      (buf.size() > 65557) ? (buf.size() - 65557) : 0;
  for (size_t i = buf.size() - 22;; --i) {
    if (rd32(i) == 0x06054b50u) {
      eocd = i;
      break;
    }
    if (i == min_off)
      break;
  }
  if (eocd == std::string::npos) {
    if (out_err) *out_err = "invalid zip (EOCD not found)";
    return false;
  }

  const uint16_t entry_count = rd16(eocd + 10);
  const uint32_t cd_size = rd32(eocd + 12);
  const uint32_t cd_off = rd32(eocd + 16);
  if (entry_count == 0 || entry_count > 1024 ||
      static_cast<uint64_t>(cd_off) + cd_size > buf.size()) {
    if (out_err) *out_err = "corrupt zip central directory";
    return false;
  }

  std::error_code ec;
  fs::create_directories(dest_dir, ec);
  const fs::path canon_dest = fs::weakly_canonical(dest_dir, ec);
  size_t pos = cd_off;
  uint64_t total_uncompressed = 0;

  for (uint16_t i = 0; i < entry_count; ++i) {
    if (pos + 46 > buf.size() || rd32(pos) != 0x02014b50u) {
      if (out_err) *out_err = "invalid central directory entry";
      return false;
    }
    const uint16_t method = rd16(pos + 10);
    const uint32_t comp_size = rd32(pos + 20);
    const uint32_t uncomp_size = rd32(pos + 24);
    const uint16_t name_len = rd16(pos + 28);
    const uint16_t extra_len = rd16(pos + 30);
    const uint16_t comment_len = rd16(pos + 32);
    const uint32_t local_off = rd32(pos + 42);
    if (pos + 46 + name_len + extra_len + comment_len > buf.size()) {
      if (out_err) *out_err = "truncated central directory entry";
      return false;
    }
    const std::string name(reinterpret_cast<const char*>(&buf[pos + 46]),
                           name_len);
    pos += 46 + name_len + extra_len + comment_len;

    // Zip-Slip path traversal protection.
    if (name.empty() || name[0] == '/' || name[0] == '\\' ||
        name.find(':') != std::string::npos ||
        name.find("..") != std::string::npos) {
      if (out_err) *out_err = "unsafe path in zip: " + name;
      return false;
    }
    if (total_uncompressed + uncomp_size > 128ULL * 1024ULL * 1024ULL) {
      if (out_err) *out_err = "zip uncompressed size limit exceeded";
      return false;
    }

    const fs::path target = dest_dir / fs::u8path(name);
    const fs::path canon_target = fs::weakly_canonical(target, ec);
    const std::wstring dest_w = canon_dest.wstring();
    const std::wstring targ_w = canon_target.wstring();
    if (targ_w.size() < dest_w.size() ||
        targ_w.compare(0, dest_w.size(), dest_w) != 0) {
      if (out_err) *out_err = "zip path escapes target directory";
      return false;
    }

    if (name.back() == '/' || name.back() == '\\') {
      fs::create_directories(target, ec);
      continue;
    }
    if (local_off + 30 > buf.size() || rd32(local_off) != 0x04034b50u) {
      if (out_err) *out_err = "invalid local file header";
      return false;
    }
    const uint16_t l_name_len = rd16(local_off + 26);
    const uint16_t l_extra_len = rd16(local_off + 28);
    const size_t data_off = local_off + 30 + l_name_len + l_extra_len;
    if (data_off + comp_size > buf.size()) {
      if (out_err) *out_err = "truncated zip file data";
      return false;
    }

    std::vector<uint8_t> plain(uncomp_size);
    if (method == 0) {
      if (comp_size != uncomp_size) {
        if (out_err) *out_err = "stored zip entry size mismatch";
        return false;
      }
      if (uncomp_size > 0)
        std::memcpy(plain.data(), &buf[data_off], uncomp_size);
    } else if (method == 8) {
      z_stream zs{};
      if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        if (out_err) *out_err = "zlib inflateInit2 failed";
        return false;
      }
      zs.next_in = const_cast<Bytef*>(&buf[data_off]);
      zs.avail_in = comp_size;
      zs.next_out = plain.empty() ? nullptr : plain.data();
      zs.avail_out = uncomp_size;
      const int zrc = inflate(&zs, Z_FINISH);
      inflateEnd(&zs);
      if (zrc != Z_STREAM_END && !(uncomp_size == 0 && zrc == Z_OK)) {
        if (out_err) *out_err = "zlib inflate failed";
        return false;
      }
    } else {
      if (out_err) *out_err = "unsupported zip compression method";
      return false;
    }

    total_uncompressed += uncomp_size;
    fs::create_directories(target.parent_path(), ec);
    std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      if (out_err) *out_err = "cannot write extracted file";
      return false;
    }
    if (!plain.empty())
      ofs.write(reinterpret_cast<const char*>(plain.data()),
                static_cast<std::streamsize>(plain.size()));
  }
  return true;
}

// Copies a local extension directory (containing manifest.json) into
// <plugins_root>/<id> and returns the installed extension ID.
bool install_extension_from_folder(const fs::path& src_dir,
                                   const fs::path& plugins_root,
                                   std::string* out_id,
                                   std::string* out_err) {
  fs::path manifest_dir = src_dir;
  if (!fs::exists(manifest_dir / "manifest.json")) {
    // Allow single-subfolder wrapper (common in zipped GitHub releases).
    std::error_code ec;
    int subdirs = 0;
    fs::path only_sub;
    for (const auto& entry : fs::directory_iterator(src_dir, ec)) {
      if (entry.is_directory()) {
        ++subdirs;
        only_sub = entry.path();
      }
    }
    if (subdirs == 1 && fs::exists(only_sub / "manifest.json"))
      manifest_dir = only_sub;
  }

  const fs::path mf_path = manifest_dir / "manifest.json";
  if (!fs::exists(mf_path)) {
    if (out_err) *out_err = "manifest.json not found in selected folder";
    return false;
  }
  const std::string id = extract_manifest_id(read_file_str(mf_path));
  if (!is_safe_ext_id(id)) {
    if (out_err) *out_err = "invalid or missing plugin id in manifest.json";
    return false;
  }

  std::error_code ec;
  fs::create_directories(plugins_root, ec);
  const fs::path dst = plugins_root / fs::u8path(id);
  if (fs::weakly_canonical(manifest_dir, ec) == fs::weakly_canonical(dst, ec)) {
    if (out_id) *out_id = id;
    return true;
  }
  fs::remove_all(dst, ec);
  fs::copy(manifest_dir, dst,
           fs::copy_options::recursive | fs::copy_options::overwrite_existing,
           ec);
  if (ec) {
    if (out_err) *out_err = "copy failed: " + ec.message();
    return false;
  }
  if (out_id) *out_id = id;
  return true;
}

std::string join_csv(const std::vector<std::string>& items,
                     const char* empty_label) {
  if (items.empty())
    return empty_label ? empty_label : "";
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out += ", ";
    out += items[i];
  }
  return out;
}

struct ExtensionsPanelState {
  SettingsContext* ctx = nullptr;
  GtkWidget* page = nullptr;
  GtkWidget* status_row = nullptr;
  GtkWidget* list_group = nullptr;
  std::vector<GtkWidget*> list_rows;
  std::string plugins_dir_utf8;
};

void show_plugin_prefs_window(ExtensionsPanelState* st,
                              const PluginListEntry& entry,
                              const std::vector<PluginUiSlotSpec>& prefs_slots) {
  GtkWidget* win = adw_window_new();
  const std::string title =
      entry.name + " — " + st->ctx->tr("Preferences", "偏好设置");
  gtk_window_set_title(GTK_WINDOW(win), title.c_str());
  gtk_window_set_default_size(GTK_WINDOW(win), 520, 440);
  if (st->page != nullptr) {
    GtkRoot* root = gtk_widget_get_root(st->page);
    if (root != nullptr && GTK_IS_WINDOW(root))
      gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(root));
  }

  GtkWidget* tv = adw_toolbar_view_new();
  GtkWidget* hb = adw_header_bar_new();
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), hb);

  GtkWidget* pref_page = adw_preferences_page_new();
  auto emit_cb = [ctx = st->ctx](const std::string& pid,
                                 const std::string& slot,
                                 const std::string& wid,
                                 const std::string& ev,
                                 const std::string& val_json) {
    const bool ok = send_plugin_ui_event(pid, slot, wid, ev, val_json);
    if (!ok && ctx && ctx->show_toast) {
      ctx->show_toast(ctx->tr("Extension is not running", "扩展当前未运行"));
    }
  };
  for (const auto& s : prefs_slots) {
    append_plugin_slot_to_preferences_page(
        ADW_PREFERENCES_PAGE(pref_page), s, emit_cb);
  }
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), pref_page);
  adw_window_set_content(ADW_WINDOW(win), tv);
  gtk_window_present(GTK_WINDOW(win));
}

void show_plugin_logs_dialog(ExtensionsPanelState* st,
                             const PluginListEntry& entry) {
  GtkWidget* win = adw_window_new();
  const std::string title =
      entry.name + " — " + st->ctx->tr("Logs", "日志");
  gtk_window_set_title(GTK_WINDOW(win), title.c_str());
  gtk_window_set_default_size(GTK_WINDOW(win), 560, 380);
  if (st->page != nullptr) {
    GtkRoot* root = gtk_widget_get_root(st->page);
    if (root != nullptr && GTK_IS_WINDOW(root))
      gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(root));
  }

  GtkWidget* tv = adw_toolbar_view_new();
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), adw_header_bar_new());

  GtkWidget* scroll = gtk_scrolled_window_new();
  gtk_widget_set_margin_top(scroll, 12);
  gtk_widget_set_margin_bottom(scroll, 12);
  gtk_widget_set_margin_start(scroll, 12);
  gtk_widget_set_margin_end(scroll, 12);

  GtkWidget* view = gtk_text_view_new();
  gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
  gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
  gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);

  std::string text;
  if (entry.recent_logs.empty()) {
    text = st->ctx->tr("No log entries recorded for this extension yet.",
                       "此扩展尚无运行日志记录。");
  } else {
    for (const auto& line : entry.recent_logs) {
      text += line;
      text.push_back('\n');
    }
  }
  if (!entry.last_error.empty()) {
    text += "\n[last_error] " + entry.last_error + "\n";
  }
  GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
  gtk_text_buffer_set_text(buf, text.c_str(), -1);

  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), scroll);
  adw_window_set_content(ADW_WINDOW(win), tv);
  gtk_window_present(GTK_WINDOW(win));
}

void rebuild_extensions_list(ExtensionsPanelState* st);

struct ActionCtx {
  ExtensionsPanelState* st = nullptr;
  std::string op;
  std::string plugin_id;
  std::string dir_utf8;
};

void perform_uninstall_confirmed(ExtensionsPanelState* st,
                                 const std::string& plugin_id,
                                 const std::string& dir_utf8) {
  bool via_ipc = false;
  std::string err;
  // Stop & disable first so child process releases file handles.
  request_plugin_action(&st->ctx->config, "disable", plugin_id, &via_ipc, &err);

  if (!dir_utf8.empty()) {
    const fs::path root = fs::u8path(st->plugins_dir_utf8);
    const fs::path target = fs::u8path(dir_utf8);
    std::error_code ec;
    const std::wstring rw = fs::weakly_canonical(root, ec).wstring();
    const std::wstring tw = fs::weakly_canonical(target, ec).wstring();
    // Guard: only delete directories strictly inside the WINOME plugins folder.
    if (!rw.empty() && tw.size() > rw.size() &&
        tw.compare(0, rw.size(), rw) == 0) {
      fs::remove_all(target, ec);
    }
  }
  request_plugin_action(&st->ctx->config, "reload", "", &via_ipc, &err);
  if (st->ctx->show_toast) {
    st->ctx->show_toast(
        std::string(st->ctx->tr("Removed extension: ", "已卸载扩展：")) +
        plugin_id);
  }
  rebuild_extensions_list(st);
}

void prompt_uninstall_extension(ExtensionsPanelState* st,
                                const PluginListEntry& entry) {
  AdwDialog* dlg = adw_alert_dialog_new(
      st->ctx->tr("Uninstall Extension?", "确定卸载此扩展？"),
      (std::string(st->ctx->tr("This will stop and delete the extension folder for ",
                               "这将停止并删除以下扩展的本地目录：")) +
       entry.name + " (" + entry.id + ").")
          .c_str());
  adw_alert_dialog_add_responses(
      ADW_ALERT_DIALOG(dlg),
      "cancel", st->ctx->tr("Cancel", "取消"),
      "remove", st->ctx->tr("Uninstall", "卸载"),
      nullptr);
  adw_alert_dialog_set_response_appearance(
      ADW_ALERT_DIALOG(dlg), "remove", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dlg), "cancel");
  adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dlg), "cancel");

  auto* actx = new ActionCtx{st, "uninstall", entry.id, entry.dir_utf8};
  g_signal_connect_data(
      dlg, "response",
      G_CALLBACK(+[](AdwAlertDialog*, const char* resp, gpointer ud) {
        auto* c = static_cast<ActionCtx*>(ud);
        if (c && resp && std::strcmp(resp, "remove") == 0)
          perform_uninstall_confirmed(c->st, c->plugin_id, c->dir_utf8);
      }),
      actx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
      static_cast<GConnectFlags>(0));
  adw_dialog_present(dlg, st->page);
}

void rebuild_extensions_list(ExtensionsPanelState* st) {
  if (st == nullptr || st->list_group == nullptr)
    return;

  for (GtkWidget* r : st->list_rows)
    adw_preferences_group_remove(ADW_PREFERENCES_GROUP(st->list_group), r);
  st->list_rows.clear();

  PluginListSnapshot snap;
  query_plugins_list(st->ctx->config, &snap);
  st->plugins_dir_utf8 = snap.plugins_dir_utf8;

  std::vector<PluginUiSlotSpec> all_slots;
  if (snap.via_ipc)
    query_plugin_ui_slots(&all_slots);

  int running_count = 0;
  int tripped_count = 0;
  for (const auto& p : snap.plugins) {
    if (p.state == "Running" || p.state == "Starting")
      ++running_count;
    else if (p.state == "Tripped")
      ++tripped_count;
  }

  char summary[256];
  if (snap.safe_mode) {
    std::snprintf(summary, sizeof(summary), "%s",
                  st->ctx->tr("Safe Mode active — all extensions paused",
                              "安全模式已启用 — 所有扩展已暂停"));
  } else if (snap.via_ipc) {
    std::snprintf(
        summary, sizeof(summary),
        st->ctx->tr("%zu installed · %d running · %d tripped",
                    "已安装 %zu 个 · 运行中 %d 个 · 已熔断 %d 个"),
        snap.plugins.size(), running_count, tripped_count);
  } else {
    std::snprintf(
        summary, sizeof(summary),
        st->ctx->tr("Offline mode · %zu extensions found on disk",
                    "离线模式 · 本地发现 %zu 个扩展"),
        snap.plugins.size());
  }
  adw_action_row_set_subtitle(ADW_ACTION_ROW(st->status_row), summary);

  if (snap.plugins.empty()) {
    GtkWidget* empty = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(empty), FALSE);
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(empty),
        st->ctx->tr("No Extensions Installed", "尚未安装任何扩展"));
    std::string hint =
        std::string(st->ctx->tr("Import a folder or .zip archive, or place plugins in: ",
                                "可点击上方导入本地目录或 .zip 扩展包，或直接放入目录：")) +
        snap.plugins_dir_utf8;
    adw_action_row_set_subtitle(ADW_ACTION_ROW(empty), hint.c_str());
    adw_action_row_add_prefix(
        ADW_ACTION_ROW(empty),
        gtk_image_new_from_icon_name("application-x-addon-symbolic"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(st->list_group), empty);
    st->list_rows.push_back(empty);
    return;
  }

  for (const auto& entry : snap.plugins) {
    GtkWidget* exp = adw_expander_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(exp), FALSE);
    const std::string title =
        entry.name + (entry.version.empty() ? "" : ("  v" + entry.version));
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(exp), title.c_str());

    std::string sub = !entry.description.empty() ? entry.description : entry.id;
    if (!entry.last_error.empty())
      sub += " · " + entry.last_error;
    adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(exp), sub.c_str());
    adw_expander_row_add_prefix(
        ADW_EXPANDER_ROW(exp),
        gtk_image_new_from_icon_name("application-x-addon-symbolic"));

    // State badge pill.
    GtkWidget* badge = gtk_label_new(entry.state.c_str());
    gtk_widget_add_css_class(badge, "caption");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    if (entry.state == "Running")
      gtk_widget_add_css_class(badge, "success");
    else if (entry.state == "Tripped")
      gtk_widget_add_css_class(badge, "error");
    else if (entry.state == "Starting")
      gtk_widget_add_css_class(badge, "warning");
    else
      gtk_widget_add_css_class(badge, "dim-label");
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), badge);

    // Collect extension's declarative preferences slots (`settings.prefs` / `settings.panel`).
    std::vector<PluginUiSlotSpec> prefs_slots;
    for (const auto& s : all_slots) {
      if (s.plugin_id == entry.id &&
          (s.slot == "settings.prefs" || s.slot == "settings.panel") &&
          !s.widgets.empty()) {
        prefs_slots.push_back(s);
      }
    }
    if (!prefs_slots.empty()) {
      GtkWidget* pref_btn =
          gtk_button_new_from_icon_name("emblem-system-symbolic");
      gtk_widget_add_css_class(pref_btn, "flat");
      gtk_widget_set_valign(pref_btn, GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text(
          pref_btn, st->ctx->tr("Extension Preferences", "扩展设置"));
      struct PrefBtnCtx {
        ExtensionsPanelState* st;
        PluginListEntry entry;
        std::vector<PluginUiSlotSpec> slots;
      };
      auto* pctx = new PrefBtnCtx{st, entry, std::move(prefs_slots)};
      g_signal_connect_data(
          pref_btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* c = static_cast<PrefBtnCtx*>(ud);
            if (c) show_plugin_prefs_window(c->st, c->entry, c->slots);
          }),
          pctx, [](gpointer p, GClosure*) { delete static_cast<PrefBtnCtx*>(p); },
          static_cast<GConnectFlags>(0));
      adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), pref_btn);
    }

    // Enable / Disable switch.
    GtkWidget* sw = gtk_switch_new();
    gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
    g_object_set_data(G_OBJECT(sw), "winome-syncing", GINT_TO_POINTER(1));
    gtk_switch_set_active(GTK_SWITCH(sw), entry.enabled ? TRUE : FALSE);
    g_object_set_data(G_OBJECT(sw), "winome-syncing", nullptr);
    auto* sw_ctx = new ActionCtx{st, "", entry.id, ""};
    g_signal_connect_data(
        sw, "notify::active",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
          if (g_object_get_data(obj, "winome-syncing") != nullptr)
            return;
          auto* c = static_cast<ActionCtx*>(ud);
          if (!c)
            return;
          const bool on = gtk_switch_get_active(GTK_SWITCH(obj)) != FALSE;
          bool via_ipc = false;
          std::string err;
          const bool ok = request_plugin_action(
              &c->st->ctx->config, on ? "enable" : "disable", c->plugin_id,
              &via_ipc, &err);
          if (c->st->ctx->show_toast) {
            c->st->ctx->show_toast(
                ok ? (on ? c->st->ctx->tr("Extension enabled", "已启用扩展")
                         : c->st->ctx->tr("Extension disabled", "已禁用扩展"))
                   : (std::string(c->st->ctx->tr("Action failed: ", "操作失败：")) +
                      err));
          }
          rebuild_extensions_list(c->st);
        }),
        sw_ctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
        static_cast<GConnectFlags>(0));
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), sw);

    // Detail Row 1: Capabilities & Mounted Slots.
    {
      GtkWidget* cap_row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(cap_row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(cap_row),
          st->ctx->tr("Permissions & Mounted Slots", "权限声明与已挂载槽位"));
      const std::string caps =
          join_csv(entry.capabilities, st->ctx->tr("None", "无"));
      const std::string slots =
          join_csv(entry.mounted_slots, st->ctx->tr("None active", "当前无挂载"));
      const std::string sub_txt =
          std::string(st->ctx->tr("Capabilities: ", "权限：")) + caps + "\n" +
          st->ctx->tr("Mounted slots: ", "扩展槽：") + slots;
      adw_action_row_set_subtitle(ADW_ACTION_ROW(cap_row), sub_txt.c_str());
      adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), cap_row);
    }

    // Detail Row 2: Runtime Isolation Stats.
    {
      GtkWidget* rt_row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(rt_row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(rt_row),
          st->ctx->tr("Process Isolation & Metadata", "进程隔离与元信息"));
      char stats_buf[256];
      std::snprintf(
          stats_buf, sizeof(stats_buf),
          st->ctx->tr("ID: %s · PID: %u · Memory Cap: %d MB · Crashes: %d",
                      "ID：%s · PID：%u · 内存上限：%d MB · 崩溃次数：%d"),
          entry.id.c_str(), entry.pid, entry.max_memory_mb, entry.crash_count);
      std::string meta = stats_buf;
      if (!entry.author.empty())
        meta += std::string(" · ") + entry.author;
      adw_action_row_set_subtitle(ADW_ACTION_ROW(rt_row), meta.c_str());
      adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), rt_row);
    }

    // Detail Row 3: Lifecycle Action Buttons.
    {
      GtkWidget* act_row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(act_row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(act_row),
          st->ctx->tr("Manage Extension", "扩展控制"));

      GtkWidget* btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
      gtk_widget_set_valign(btn_box, GTK_ALIGN_CENTER);

      // Restart or Reset Circuit Breaker.
      const bool tripped = (entry.state == "Tripped");
      GtkWidget* restart_btn = gtk_button_new_with_label(
          tripped ? st->ctx->tr("Reset Breaker", "重置熔断")
                  : st->ctx->tr("Restart", "重启"));
      if (tripped)
        gtk_widget_add_css_class(restart_btn, "suggested-action");
      gtk_widget_set_sensitive(restart_btn, snap.via_ipc && entry.enabled);
      auto* rctx =
          new ActionCtx{st, tripped ? "reset" : "restart", entry.id, ""};
      g_signal_connect_data(
          restart_btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* c = static_cast<ActionCtx*>(ud);
            if (!c) return;
            bool via_ipc = false;
            std::string err;
            const bool ok = request_plugin_action(
                &c->st->ctx->config, c->op, c->plugin_id, &via_ipc, &err);
            if (c->st->ctx->show_toast) {
              c->st->ctx->show_toast(
                  ok ? c->st->ctx->tr("Extension restarted", "扩展已重启")
                     : err);
            }
            rebuild_extensions_list(c->st);
          }),
          rctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
          static_cast<GConnectFlags>(0));
      gtk_box_append(GTK_BOX(btn_box), restart_btn);

      // Logs button.
      GtkWidget* logs_btn =
          gtk_button_new_with_label(st->ctx->tr("Logs", "日志"));
      struct LogsCtx {
        ExtensionsPanelState* st;
        PluginListEntry entry;
      };
      auto* lctx = new LogsCtx{st, entry};
      g_signal_connect_data(
          logs_btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* c = static_cast<LogsCtx*>(ud);
            if (c) show_plugin_logs_dialog(c->st, c->entry);
          }),
          lctx, [](gpointer p, GClosure*) { delete static_cast<LogsCtx*>(p); },
          static_cast<GConnectFlags>(0));
      gtk_box_append(GTK_BOX(btn_box), logs_btn);

      // Open extension directory.
      if (!entry.dir_utf8.empty()) {
        GtkWidget* dir_btn =
            gtk_button_new_from_icon_name("folder-open-symbolic");
        gtk_widget_set_tooltip_text(
            dir_btn, st->ctx->tr("Open Extension Folder", "打开扩展目录"));
        auto* dctx = new std::string(entry.dir_utf8);
        g_signal_connect_data(
            dir_btn, "clicked",
            G_CALLBACK(+[](GtkButton*, gpointer ud) {
              const auto* path = static_cast<std::string*>(ud);
              if (path && !path->empty()) {
                const std::wstring wp = utf8_to_wide_ext(*path);
                ShellExecuteW(nullptr, L"open", wp.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
              }
            }),
            dctx, [](gpointer p, GClosure*) { delete static_cast<std::string*>(p); },
            static_cast<GConnectFlags>(0));
        gtk_box_append(GTK_BOX(btn_box), dir_btn);
      }

      // Uninstall button.
      GtkWidget* del_btn =
          gtk_button_new_from_icon_name("user-trash-symbolic");
      gtk_widget_add_css_class(del_btn, "destructive-action");
      gtk_widget_set_tooltip_text(
          del_btn, st->ctx->tr("Uninstall Extension", "卸载扩展"));
      struct DelCtx {
        ExtensionsPanelState* st;
        PluginListEntry entry;
      };
      auto* uctx = new DelCtx{st, entry};
      g_signal_connect_data(
          del_btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* c = static_cast<DelCtx*>(ud);
            if (c) prompt_uninstall_extension(c->st, c->entry);
          }),
          uctx, [](gpointer p, GClosure*) { delete static_cast<DelCtx*>(p); },
          static_cast<GConnectFlags>(0));
      gtk_box_append(GTK_BOX(btn_box), del_btn);

      adw_action_row_add_suffix(ADW_ACTION_ROW(act_row), btn_box);
      adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), act_row);
    }

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(st->list_group), exp);
    st->list_rows.push_back(exp);
  }
}

void on_import_folder_ready(GObject* src, GAsyncResult* res, gpointer ud) {
  auto* st = static_cast<ExtensionsPanelState*>(ud);
  GError* gerr = nullptr;
  GFile* file =
      gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(src), res, &gerr);
  if (gerr != nullptr) {
    g_error_free(gerr);
    return;
  }
  if (file == nullptr)
    return;
  char* raw_path = g_file_get_path(file);
  g_object_unref(file);
  if (raw_path == nullptr)
    return;
  const fs::path picked = fs::u8path(raw_path);
  g_free(raw_path);

  std::string installed_id;
  std::string err;
  if (!install_extension_from_folder(picked, fs::u8path(st->plugins_dir_utf8),
                                     &installed_id, &err)) {
    if (st->ctx->show_toast) {
      st->ctx->show_toast(
          std::string(st->ctx->tr("Import failed: ", "导入失败：")) + err);
    }
    return;
  }
  bool via_ipc = false;
  request_plugin_action(&st->ctx->config, "reload", "", &via_ipc, &err);
  if (st->ctx->show_toast) {
    st->ctx->show_toast(
        std::string(st->ctx->tr("Installed extension: ", "已安装扩展：")) +
        installed_id);
  }
  rebuild_extensions_list(st);
}

void on_import_zip_ready(GObject* src, GAsyncResult* res, gpointer ud) {
  auto* st = static_cast<ExtensionsPanelState*>(ud);
  GError* gerr = nullptr;
  GFile* file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, &gerr);
  if (gerr != nullptr) {
    g_error_free(gerr);
    return;
  }
  if (file == nullptr)
    return;
  char* raw_path = g_file_get_path(file);
  g_object_unref(file);
  if (raw_path == nullptr)
    return;
  const fs::path zip_path = fs::u8path(raw_path);
  g_free(raw_path);

  wchar_t tmp_dir[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp_dir);
  const fs::path staging =
      fs::path(tmp_dir) /
      (L"winome_ext_stage_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
       std::to_wstring(GetTickCount64()));

  std::string err;
  std::string installed_id;
  bool ok = extract_zip_safely(zip_path, staging, &err);
  if (ok) {
    ok = install_extension_from_folder(
        staging, fs::u8path(st->plugins_dir_utf8), &installed_id, &err);
  }
  std::error_code ec;
  fs::remove_all(staging, ec);

  if (!ok) {
    if (st->ctx->show_toast) {
      st->ctx->show_toast(
          std::string(st->ctx->tr("ZIP install failed: ", "ZIP 导入失败：")) +
          err);
    }
    return;
  }
  bool via_ipc = false;
  request_plugin_action(&st->ctx->config, "reload", "", &via_ipc, &err);
  if (st->ctx->show_toast) {
    st->ctx->show_toast(
        std::string(st->ctx->tr("Installed extension: ", "已安装扩展：")) +
        installed_id);
  }
  rebuild_extensions_list(st);
}

}  // namespace

GtkWidget* create_extensions_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  auto* st = new ExtensionsPanelState{};
  st->ctx = ctx;
  st->page = page;
  g_object_set_data_full(
      G_OBJECT(page), "winome-ext-state", st,
      [](gpointer p) { delete static_cast<ExtensionsPanelState*>(p); });

  // --- Group 1: Overview & Quick Actions ---
  GtkWidget* hdr_group = adw_preferences_group_new();
  adw_preferences_group_set_title(
      ADW_PREFERENCES_GROUP(hdr_group),
      ctx->tr("Extensions & Extension Slots", "扩展与扩展槽管理"));
  adw_preferences_group_set_description(
      ADW_PREFERENCES_GROUP(hdr_group),
      ctx->tr("Out-of-process stdio JSON extensions isolated via Win32 Job Objects "
              "with declarative GNOME / Adwaita UI slots across the desktop.",
              "通过 Win32 Job Object 隔离的进程外扩展，支持在顶栏、控制中心、日历、概览搜索、右键菜单与设置中声明式挂载 GNOME / Adwaita 组件。"));

  st->status_row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(st->status_row), FALSE);
  adw_preferences_row_set_title(
      ADW_PREFERENCES_ROW(st->status_row),
      ctx->tr("Extension Host Status", "扩展宿主状态"));
  adw_action_row_add_prefix(
      ADW_ACTION_ROW(st->status_row),
      gtk_image_new_from_icon_name("application-x-addon-symbolic"));

  GtkWidget* reload_btn = gtk_button_new_with_label(ctx->tr("Reload", "重载"));
  gtk_widget_set_valign(reload_btn, GTK_ALIGN_CENTER);
  g_signal_connect(
      reload_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ExtensionsPanelState*>(ud);
        bool via_ipc = false;
        std::string err;
        request_plugin_action(&s->ctx->config, "reload", "", &via_ipc, &err);
        rebuild_extensions_list(s);
        if (s->ctx->show_toast) {
          s->ctx->show_toast(
              via_ipc ? s->ctx->tr("Extensions reloaded", "已重载扩展")
                      : s->ctx->tr("Rescanned local extensions", "已重新扫描本地扩展"));
        }
      }),
      st);
  adw_action_row_add_suffix(ADW_ACTION_ROW(st->status_row), reload_btn);
  adw_preferences_group_add(ADW_PREFERENCES_GROUP(hdr_group), st->status_row);

  // Import & Folder Actions row.
  GtkWidget* import_row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(import_row), FALSE);
  adw_preferences_row_set_title(
      ADW_PREFERENCES_ROW(import_row),
      ctx->tr("Install or Browse Extensions", "安装或浏览本地扩展"));
  adw_action_row_set_subtitle(
      ADW_ACTION_ROW(import_row),
      ctx->tr("Import an unpacked plugin folder or .zip package containing manifest.json",
              "导入包含 manifest.json 的本地扩展文件夹或 .zip 压缩包"));

  GtkWidget* import_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_valign(import_box, GTK_ALIGN_CENTER);

  GtkWidget* folder_btn =
      gtk_button_new_with_label(ctx->tr("Import Folder…", "导入文件夹…"));
  g_signal_connect(
      folder_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ExtensionsPanelState*>(ud);
        GtkFileDialog* dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(
            dlg, s->ctx->tr("Select Extension Folder", "选择扩展文件夹"));
        GtkRoot* root = gtk_widget_get_root(s->page);
        GtkWindow* parent =
            (root && GTK_IS_WINDOW(root)) ? GTK_WINDOW(root) : nullptr;
        gtk_file_dialog_select_folder(dlg, parent, nullptr,
                                      on_import_folder_ready, s);
        g_object_unref(dlg);
      }),
      st);
  gtk_box_append(GTK_BOX(import_box), folder_btn);

  GtkWidget* zip_btn =
      gtk_button_new_with_label(ctx->tr("Import .zip…", "导入 .zip…"));
  gtk_widget_add_css_class(zip_btn, "suggested-action");
  g_signal_connect(
      zip_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ExtensionsPanelState*>(ud);
        GtkFileDialog* dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(
            dlg, s->ctx->tr("Select Extension .zip Package", "选择扩展 .zip 压缩包"));
        GtkFileFilter* flt = gtk_file_filter_new();
        gtk_file_filter_set_name(flt, "ZIP Archives (*.zip)");
        gtk_file_filter_add_pattern(flt, "*.zip");
        GListStore* filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
        g_list_store_append(filters, flt);
        gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
        g_object_unref(flt);
        g_object_unref(filters);

        GtkRoot* root = gtk_widget_get_root(s->page);
        GtkWindow* parent =
            (root && GTK_IS_WINDOW(root)) ? GTK_WINDOW(root) : nullptr;
        gtk_file_dialog_open(dlg, parent, nullptr, on_import_zip_ready, s);
        g_object_unref(dlg);
      }),
      st);
  gtk_box_append(GTK_BOX(import_box), zip_btn);

  GtkWidget* open_dir_btn =
      gtk_button_new_from_icon_name("folder-open-symbolic");
  gtk_widget_set_tooltip_text(
      open_dir_btn, ctx->tr("Open Plugins Directory", "打开插件目录"));
  g_signal_connect(
      open_dir_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ExtensionsPanelState*>(ud);
        if (!s->plugins_dir_utf8.empty()) {
          const std::wstring wdir = utf8_to_wide_ext(s->plugins_dir_utf8);
          CreateDirectoryW(wdir.c_str(), nullptr);
          ShellExecuteW(nullptr, L"open", wdir.c_str(), nullptr, nullptr,
                        SW_SHOWNORMAL);
        }
      }),
      st);
  gtk_box_append(GTK_BOX(import_box), open_dir_btn);

  adw_action_row_add_suffix(ADW_ACTION_ROW(import_row), import_box);
  adw_preferences_group_add(ADW_PREFERENCES_GROUP(hdr_group), import_row);
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(hdr_group));

  // --- Group 2: Installed Extensions List ---
  st->list_group = adw_preferences_group_new();
  adw_preferences_group_set_title(
      ADW_PREFERENCES_GROUP(st->list_group),
      ctx->tr("Installed Extensions", "已安装扩展"));
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(st->list_group));

  rebuild_extensions_list(st);
  return page;
}

}  // namespace winome::settings
