// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native GNOME Extensions Manager panel (`extensions`) for winome-settings.exe
// (P5-5). Clean-room GPL-2.0-only implementation powered by libadwaita 1.10.

#include "panel-extensions.h"

#include "host-utils.h"
#include "plugin-ui-adw.h"
#include "shell-client.h"
#include "shell-touch-compat.h"

#include <adwaita.h>
#include <shellapi.h>
#include <windows.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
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

// Copies a local extension or standalone DEV module directory (containing
// manifest.json or module.json) into <plugins_root>/<id> and returns its ID.
bool install_extension_from_folder(const fs::path& src_dir,
                                   const fs::path& plugins_root,
                                   std::string* out_id,
                                   bool* out_is_dev_module,
                                   std::string* out_err) {
  if (out_is_dev_module) *out_is_dev_module = false;
  auto has_descriptor = [](const fs::path& dir) {
    return fs::exists(dir / "manifest.json") || fs::exists(dir / "module.json");
  };

  fs::path manifest_dir = src_dir;
  if (!has_descriptor(manifest_dir)) {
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
    if (subdirs == 1 && has_descriptor(only_sub))
      manifest_dir = only_sub;
  }

  const bool has_manifest = fs::exists(manifest_dir / "manifest.json");
  const bool has_module = fs::exists(manifest_dir / "module.json");
  if (!has_manifest && !has_module) {
    if (out_err) *out_err = "manifest.json or module.json not found in selected folder";
    return false;
  }
  const fs::path desc_path =
      has_manifest ? (manifest_dir / "manifest.json")
                   : (manifest_dir / "module.json");
  const std::string raw = read_file_str(desc_path);
  const std::string id = extract_manifest_id(raw);
  if (!is_safe_ext_id(id)) {
    if (out_err) *out_err = "invalid or missing id in manifest.json / module.json";
    return false;
  }
  const bool is_standalone_mod =
      (!has_manifest && has_module) ||
      (raw.find("\"winome.dev-module\"") != std::string::npos &&
       raw.find("\"exec\"") == std::string::npos);
  if (out_is_dev_module) *out_is_dev_module = is_standalone_mod;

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
  GtkWidget* modules_group = nullptr;
  std::vector<GtkWidget*> module_rows;
  std::string modules_dir_utf8;
  guint settle_timer_id = 0;
  int settle_retries = 0;
  std::shared_ptr<std::atomic<bool>> alive =
      std::make_shared<std::atomic<bool>>(true);

  ~ExtensionsPanelState() {
    if (alive)
      alive->store(false, std::memory_order_release);
    if (settle_timer_id != 0) {
      g_source_remove(settle_timer_id);
      settle_timer_id = 0;
    }
  }
};

void rebuild_extensions_list(ExtensionsPanelState* st);
void rebuild_dev_modules_list(ExtensionsPanelState* st);

// Run plugin lifecycle IPC off the Settings GTK main thread so a slow stop,
// restart, or IPC timeout never stalls the Settings window.
void run_plugin_action_async(ExtensionsPanelState* st,
                             GtkWidget* trigger_widget,
                             std::string op,
                             std::string plugin_id,
                             std::string ok_toast,
                             std::string err_prefix,
                             bool rebuild_dev_modules) {
  if (st == nullptr || st->ctx == nullptr)
    return;
  if (trigger_widget != nullptr)
    gtk_widget_set_sensitive(trigger_widget, FALSE);

  auto alive = st->alive;
  WinomeConfig cfg_copy = st->ctx->config;
  std::thread([st, alive = std::move(alive), cfg_copy = std::move(cfg_copy),
               op = std::move(op), plugin_id = std::move(plugin_id),
               ok_toast = std::move(ok_toast),
               err_prefix = std::move(err_prefix),
               rebuild_dev_modules]() mutable {
    bool via_ipc = false;
    std::string err;
    const bool ok =
        request_plugin_action(&cfg_copy, op, plugin_id, &via_ipc, &err);

    struct DonePayload {
      ExtensionsPanelState* st;
      std::shared_ptr<std::atomic<bool>> alive;
      std::vector<std::string> disabled_plugins;
      std::vector<std::string> dev_allowed_plugins;
      bool ok;
      std::string ok_toast;
      std::string err_prefix;
      std::string err;
      bool rebuild_dev_modules;
    };
    auto* done = new DonePayload{
        st,
        std::move(alive),
        std::move(cfg_copy.disabled_plugins),
        std::move(cfg_copy.dev_allowed_plugins),
        ok,
        std::move(ok_toast),
        std::move(err_prefix),
        std::move(err),
        rebuild_dev_modules,
    };
    g_idle_add(
        +[](gpointer ud) -> gboolean {
          std::unique_ptr<DonePayload> d(static_cast<DonePayload*>(ud));
          if (!d || !d->alive || !d->alive->load(std::memory_order_acquire) ||
              d->st == nullptr || d->st->ctx == nullptr) {
            return G_SOURCE_REMOVE;
          }
          if (d->ok) {
            d->st->ctx->config.disabled_plugins = std::move(d->disabled_plugins);
            d->st->ctx->config.dev_allowed_plugins =
                std::move(d->dev_allowed_plugins);
          }
          if (d->st->ctx->show_toast) {
            d->st->ctx->show_toast(d->ok ? d->ok_toast
                                         : (d->err_prefix + d->err));
          }
          d->st->settle_retries = 0;
          rebuild_extensions_list(d->st);
          if (d->rebuild_dev_modules)
            rebuild_dev_modules_list(d->st);
          return G_SOURCE_REMOVE;
        },
        done);
  }).detach();
}

gboolean on_starting_settle_timer(gpointer ud) {
  auto* st = static_cast<ExtensionsPanelState*>(ud);
  if (st == nullptr)
    return G_SOURCE_REMOVE;
  st->settle_timer_id = 0;
  rebuild_extensions_list(st);
  return G_SOURCE_REMOVE;
}

void schedule_starting_settle_refresh(ExtensionsPanelState* st) {
  if (st == nullptr || st->settle_timer_id != 0 || st->settle_retries >= 5)
    return;
  ++st->settle_retries;
  st->settle_timer_id = g_timeout_add(450, on_starting_settle_timer, st);
}

const char* friendly_state_label(SettingsContext* ctx, const std::string& state) {
  if (state == "Running")  return ctx->tr("Running", "运行中");
  if (state == "Starting") return ctx->tr("Starting", "启动中");
  if (state == "Stopped")  return ctx->tr("Stopped", "已停止");
  if (state == "Tripped")  return ctx->tr("Tripped", "已熔断");
  if (state == "Disabled") return ctx->tr("Disabled", "已禁用");
  if (state == "Offline")  return ctx->tr("Offline", "离线");
  return state.c_str();
}

std::string friendly_slot_label(SettingsContext* ctx, const std::string& slot) {
  if (slot.rfind("quick_settings", 0) == 0)
    return ctx->tr("Quick Settings", "控制中心");
  if (slot == "settings.prefs" || slot == "settings.panel")
    return ctx->tr("Extension Preferences", "扩展设置");
  if (slot.rfind("settings.group:", 0) == 0)
    return ctx->tr("Settings Panel", "设置页面");
  if (slot.rfind("topbar", 0) == 0)
    return ctx->tr("Top Bar", "顶栏");
  if (slot == "overview.search")
    return ctx->tr("Overview Search", "概览搜索");
  if (slot.rfind("calendar", 0) == 0)
    return ctx->tr("Calendar", "日历");
  if (slot.rfind("tray", 0) == 0)
    return ctx->tr("System Tray", "系统托盘");
  if (slot.find("context_menu") != std::string::npos)
    return ctx->tr("Context Menu", "右键菜单");
  return slot;
}

const char* friendly_trigger_label(SettingsContext* ctx, const std::string& trig) {
  if (trig == "manual")             return ctx->tr("Manual", "手动触发");
  if (trig == "startup")            return ctx->tr("On Startup", "启动时");
  if (trig == "overview_open")      return ctx->tr("On Overview", "打开概览时");
  if (trig == "wallpaper_changed")  return ctx->tr("On Wallpaper Change", "切换壁纸时");
  if (trig == "desktop_changed")    return ctx->tr("On Workspace Switch", "切换工作区时");
  if (trig == "theme_changed")      return ctx->tr("On Theme Change", "切换主题时");
  if (trig == "fullscreen_changed") return ctx->tr("On Fullscreen Change", "全屏状态变化时");
  if (trig == "session_unlock")     return ctx->tr("On Unlock", "解锁屏幕时");
  if (trig == "power_changed")      return ctx->tr("On Power Change", "电源状态变化时");
  return trig.c_str();
}

void on_new_standalone_mod_clicked(GtkButton*, gpointer ud) {
  auto* s = static_cast<ExtensionsPanelState*>(ud);
  AdwDialog* dlg = adw_dialog_new();
  adw_dialog_set_title(dlg, s->ctx->tr("New DEV Module", "新建 DEV 模块"));
  adw_dialog_set_content_width(dlg, 520);
  adw_dialog_set_content_height(dlg, 500);
  GtkWidget* tv = adw_toolbar_view_new();
  GtkWidget* hb = adw_header_bar_new();
  GtkWidget* save_btn = gtk_button_new_with_label(s->ctx->tr("Save", "保存"));
  gtk_widget_add_css_class(save_btn, "suggested-action");
  adw_header_bar_pack_end(ADW_HEADER_BAR(hb), save_btn);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), hb);

  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_top(box, 14);
  gtk_widget_set_margin_bottom(box, 14);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);

  GtkWidget* id_entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(
      GTK_ENTRY(id_entry),
      s->ctx->tr("Module ID (e.g. my-overview-style)",
                 "模块 ID（例如 my-overview-style）"));
  gtk_box_append(GTK_BOX(box), id_entry);

  GtkWidget* name_entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(
      GTK_ENTRY(name_entry), s->ctx->tr("Display Name", "显示名称"));
  gtk_box_append(GTK_BOX(box), name_entry);

  static const char* kTriggers[] = {
      "manual", "startup", "overview_open", "wallpaper_changed",
      "desktop_changed", "theme_changed", "fullscreen_changed",
      "session_unlock", "power_changed", nullptr};
  GtkWidget* trig_dd = gtk_drop_down_new_from_strings(kTriggers);
  gtk_box_append(GTK_BOX(box), trig_dd);

  GtkWidget* cmd_lbl = gtk_label_new(
      s->ctx->tr("DEV Commands (one per line):", "DEV 控制命令（每行一条）："));
  gtk_label_set_xalign(GTK_LABEL(cmd_lbl), 0.0f);
  gtk_box_append(GTK_BOX(box), cmd_lbl);

  GtkWidget* cmd_view = gtk_text_view_new();
  gtk_text_view_set_monospace(GTK_TEXT_VIEW(cmd_view), TRUE);
  gtk_widget_set_size_request(cmd_view, -1, 130);
  GtkWidget* cmd_sc = gtk_scrolled_window_new();
  winome::configure_touch_scrolled_window(cmd_sc, -1);
  gtk_scrolled_window_set_propagate_natural_width(
      GTK_SCROLLED_WINDOW(cmd_sc), FALSE);
  gtk_scrolled_window_set_propagate_natural_height(
      GTK_SCROLLED_WINDOW(cmd_sc), FALSE);
  gtk_widget_set_vexpand(cmd_sc, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(cmd_sc), cmd_view);
  gtk_box_append(GTK_BOX(box), cmd_sc);

  GtkWidget* cln_lbl = gtk_label_new(
      s->ctx->tr("Cleanup Commands (optional, one per line):",
                 "清理命令（可选，每行一条）："));
  gtk_label_set_xalign(GTK_LABEL(cln_lbl), 0.0f);
  gtk_box_append(GTK_BOX(box), cln_lbl);

  GtkWidget* cln_view = gtk_text_view_new();
  gtk_text_view_set_monospace(GTK_TEXT_VIEW(cln_view), TRUE);
  gtk_widget_set_size_request(cln_view, -1, 72);
  GtkWidget* cln_sc = gtk_scrolled_window_new();
  winome::configure_touch_scrolled_window(cln_sc, -1);
  gtk_scrolled_window_set_propagate_natural_width(
      GTK_SCROLLED_WINDOW(cln_sc), FALSE);
  gtk_scrolled_window_set_propagate_natural_height(
      GTK_SCROLLED_WINDOW(cln_sc), FALSE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(cln_sc), cln_view);
  gtk_box_append(GTK_BOX(box), cln_sc);

  struct NewModCtx {
    ExtensionsPanelState* st;
    AdwDialog* dlg;
    GtkWidget* id_entry;
    GtkWidget* name_entry;
    GtkWidget* trig_dd;
    GtkWidget* cmd_view;
    GtkWidget* cln_view;
  };
  auto* nctx = new NewModCtx{s, dlg, id_entry, name_entry, trig_dd,
                             cmd_view, cln_view};
  auto on_save = +[](GtkButton*, gpointer ud2) {
    auto* c = static_cast<NewModCtx*>(ud2);
    auto read_lines = [](GtkWidget* tv_w) {
      std::vector<std::string> lines;
      GtkTextBuffer* b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv_w));
      GtkTextIter s0, s1;
      gtk_text_buffer_get_bounds(b, &s0, &s1);
      char* txt = gtk_text_buffer_get_text(b, &s0, &s1, FALSE);
      if (txt != nullptr) {
        std::string all(txt);
        g_free(txt);
        size_t p = 0;
        while (p < all.size()) {
          size_t nl = all.find('\n', p);
          if (nl == std::string::npos) nl = all.size();
          std::string ln = all.substr(p, nl - p);
          while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' '))
            ln.pop_back();
          if (!ln.empty()) lines.push_back(std::move(ln));
          p = (nl < all.size()) ? (nl + 1) : all.size();
        }
      }
      return lines;
    };
    DevModuleSpec spec;
    spec.id = gtk_editable_get_text(GTK_EDITABLE(c->id_entry));
    spec.name = gtk_editable_get_text(GTK_EDITABLE(c->name_entry));
    spec.owner_plugin.clear();  // Explicitly standalone decoupled module.
    static const char* kT[] = {
        "manual", "startup", "overview_open", "wallpaper_changed",
        "desktop_changed", "theme_changed", "fullscreen_changed",
        "session_unlock", "power_changed"};
    const guint tidx = gtk_drop_down_get_selected(GTK_DROP_DOWN(c->trig_dd));
    spec.trigger = (tidx < 9) ? kT[tidx] : "manual";
    spec.enabled = true;
    spec.commands = read_lines(c->cmd_view);
    spec.cleanup_commands = read_lines(c->cln_view);

    bool via_ipc = false;
    std::string err;
    if (!request_dev_module_save(spec, &via_ipc, &err)) {
      if (c->st->ctx->show_toast)
        c->st->ctx->show_toast(err);
      return;
    }
    if (c->st->ctx->show_toast) {
      c->st->ctx->show_toast(
          c->st->ctx->tr("DEV module saved", "已保存 DEV 模块"));
    }
    adw_dialog_close(c->dlg);
    rebuild_dev_modules_list(c->st);
  };
  g_signal_connect_data(
      save_btn, "clicked", G_CALLBACK(on_save), nctx,
      [](gpointer p, GClosure*) { delete static_cast<NewModCtx*>(p); },
      static_cast<GConnectFlags>(0));

  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), box);
  adw_dialog_set_child(dlg, tv);
  adw_dialog_present(dlg, s->page);
}

void show_plugin_prefs_window(ExtensionsPanelState* st,
                              const PluginListEntry& entry,
                              const std::vector<PluginUiSlotSpec>& fallback_slots) {
  // Fetch live slot state so sliders/switches always reflect latest values.
  std::vector<PluginUiSlotSpec> live_all;
  std::vector<PluginUiSlotSpec> effective_slots;
  if (query_plugin_ui_slots(&live_all)) {
    for (const auto& s : live_all) {
      if (s.plugin_id == entry.id &&
          (s.slot == "settings.prefs" || s.slot == "settings.panel") &&
          !s.widgets.empty()) {
        effective_slots.push_back(s);
      }
    }
  }
  if (effective_slots.empty())
    effective_slots = fallback_slots;

  // Use native AdwPreferencesDialog (in-window sheet) rather than a secondary
  // Win32 top-level AdwWindow so closing it never triggers GTK4/Win32 owned
  // HWND activation/Z-order loss or hides the main Settings window.
  AdwDialog* dlg = adw_preferences_dialog_new();
  const std::string title =
      entry.name + " — " + st->ctx->tr("Preferences", "偏好设置");
  adw_dialog_set_title(dlg, title.c_str());
  adw_dialog_set_content_width(dlg, 540);
  adw_dialog_set_content_height(dlg, 460);
  adw_preferences_dialog_set_search_enabled(ADW_PREFERENCES_DIALOG(dlg), FALSE);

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
  for (const auto& s : effective_slots) {
    append_plugin_slot_to_preferences_page(
        ADW_PREFERENCES_PAGE(pref_page), s, emit_cb);
  }
  adw_preferences_dialog_add(ADW_PREFERENCES_DIALOG(dlg),
                             ADW_PREFERENCES_PAGE(pref_page));
  adw_dialog_present(dlg, st->page);
}

struct LiveLogsDialogState {
  SettingsContext* ctx = nullptr;
  std::string plugin_id;
  std::string fallback_error;
  GtkWidget* text_view = nullptr;
  GtkWidget* status_lbl = nullptr;
};

void refresh_plugin_logs_dialog(LiveLogsDialogState* ls) {
  if (ls == nullptr || ls->text_view == nullptr)
    return;
  std::vector<std::string> lines;
  std::string last_err;
  bool via_ipc = false;
  query_plugin_live_logs(ls->plugin_id, &lines, &last_err, &via_ipc);
  if (last_err.empty())
    last_err = ls->fallback_error;

  std::string text;
  if (lines.empty()) {
    text = via_ipc
               ? ls->ctx->tr("No log entries recorded for this extension yet.",
                             "此扩展尚无运行日志记录。")
               : ls->ctx->tr("WINOME Shell is offline — cannot fetch live logs.",
                             "WINOME Shell 当前离线，无法获取实时日志。");
  } else {
    for (const auto& line : lines) {
      text += line;
      text.push_back('\n');
    }
  }
  if (!last_err.empty()) {
    text += "\n[last_error] " + last_err + "\n";
  }
  GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ls->text_view));
  gtk_text_buffer_set_text(buf, text.c_str(), -1);

  GtkTextIter end_it;
  gtk_text_buffer_get_end_iter(buf, &end_it);
  GtkTextMark* end_mark = gtk_text_buffer_get_insert(buf);
  gtk_text_buffer_place_cursor(buf, &end_it);
  gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(ls->text_view), end_mark,
                               0.0, FALSE, 0.0, 1.0);

  if (ls->status_lbl != nullptr) {
    char sb[128];
    if (via_ipc) {
      std::snprintf(sb, sizeof(sb),
                    ls->ctx->tr("%zu live log line(s)", "实时日志：%zu 行"),
                    lines.size());
    } else {
      std::snprintf(sb, sizeof(sb), "%s",
                    ls->ctx->tr("Offline", "离线"));
    }
    gtk_label_set_text(GTK_LABEL(ls->status_lbl), sb);
  }
}

void on_logs_refresh_clicked(GtkButton*, gpointer ud) {
  refresh_plugin_logs_dialog(static_cast<LiveLogsDialogState*>(ud));
}

void on_logs_copy_clicked(GtkButton*, gpointer ud) {
  auto* ls = static_cast<LiveLogsDialogState*>(ud);
  if (ls == nullptr || ls->text_view == nullptr)
    return;
  GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ls->text_view));
  GtkTextIter s0, s1;
  gtk_text_buffer_get_bounds(buf, &s0, &s1);
  char* txt = gtk_text_buffer_get_text(buf, &s0, &s1, FALSE);
  if (txt != nullptr) {
    GdkDisplay* disp = gtk_widget_get_display(ls->text_view);
    if (disp != nullptr) {
      GdkClipboard* cb = gdk_display_get_clipboard(disp);
      if (cb != nullptr)
        gdk_clipboard_set_text(cb, txt);
    }
    g_free(txt);
    if (ls->ctx && ls->ctx->show_toast)
      ls->ctx->show_toast(ls->ctx->tr("Logs copied", "已复制日志"));
  }
}

void show_plugin_logs_dialog(ExtensionsPanelState* st,
                             const PluginListEntry& entry) {
  AdwDialog* dlg = adw_dialog_new();
  const std::string title =
      entry.name + " — " + st->ctx->tr("Logs", "日志");
  adw_dialog_set_title(dlg, title.c_str());
  adw_dialog_set_content_width(dlg, 640);
  adw_dialog_set_content_height(dlg, 440);

  auto* ls = new LiveLogsDialogState{};
  ls->ctx = st->ctx;
  ls->plugin_id = entry.id;
  ls->fallback_error = entry.last_error;
  g_object_set_data_full(
      G_OBJECT(dlg), "winome-live-logs", ls,
      [](gpointer p) { delete static_cast<LiveLogsDialogState*>(p); });

  GtkWidget* tv = adw_toolbar_view_new();
  GtkWidget* hb = adw_header_bar_new();

  GtkWidget* refresh_btn =
      gtk_button_new_from_icon_name("view-refresh-symbolic");
  gtk_widget_set_tooltip_text(refresh_btn,
                              st->ctx->tr("Refresh Live Logs", "刷新实时日志"));
  g_signal_connect(refresh_btn, "clicked",
                   G_CALLBACK(on_logs_refresh_clicked), ls);
  adw_header_bar_pack_start(ADW_HEADER_BAR(hb), refresh_btn);

  GtkWidget* copy_btn = gtk_button_new_from_icon_name("edit-copy-symbolic");
  gtk_widget_set_tooltip_text(copy_btn, st->ctx->tr("Copy Logs", "复制日志"));
  g_signal_connect(copy_btn, "clicked", G_CALLBACK(on_logs_copy_clicked), ls);
  adw_header_bar_pack_start(ADW_HEADER_BAR(hb), copy_btn);

  ls->status_lbl = gtk_label_new("");
  gtk_widget_add_css_class(ls->status_lbl, "caption");
  gtk_widget_add_css_class(ls->status_lbl, "dim-label");
  adw_header_bar_pack_end(ADW_HEADER_BAR(hb), ls->status_lbl);

  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), hb);

  GtkWidget* scroll = gtk_scrolled_window_new();
  winome::configure_touch_scrolled_window(scroll, -1);
  gtk_scrolled_window_set_propagate_natural_width(
      GTK_SCROLLED_WINDOW(scroll), FALSE);
  gtk_scrolled_window_set_propagate_natural_height(
      GTK_SCROLLED_WINDOW(scroll), FALSE);
  gtk_widget_set_margin_top(scroll, 12);
  gtk_widget_set_margin_bottom(scroll, 12);
  gtk_widget_set_margin_start(scroll, 12);
  gtk_widget_set_margin_end(scroll, 12);

  GtkWidget* view = gtk_text_view_new();
  gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
  gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
  gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
  ls->text_view = view;

  refresh_plugin_logs_dialog(ls);

  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), scroll);
  adw_dialog_set_child(dlg, tv);
  adw_dialog_present(dlg, st->page);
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
  // Stop synchronously first so child processes release file handles before
  // directory removal, then persist disabled state.
  request_plugin_action(&st->ctx->config, "stop", plugin_id, &via_ipc, &err);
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
  request_dev_module_action("reload", "", &via_ipc, &err);
  if (st->ctx->show_toast) {
    st->ctx->show_toast(
        std::string(st->ctx->tr("Removed extension: ", "已卸载扩展：")) +
        plugin_id);
  }
  rebuild_extensions_list(st);
  rebuild_dev_modules_list(st);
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
  bool any_starting = false;
  for (const auto& p : snap.plugins) {
    if (p.state == "Starting")
      any_starting = true;
    if (p.state == "Running" || p.state == "Starting")
      ++running_count;
    else if (p.state == "Tripped")
      ++tripped_count;
  }
  if (snap.via_ipc && any_starting)
    schedule_starting_settle_refresh(st);
  else
    st->settle_retries = 0;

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
    GtkWidget* badge = gtk_label_new(friendly_state_label(st->ctx, entry.state));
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
          if (!c || !c->st || !c->st->ctx)
            return;
          const bool on = gtk_switch_get_active(GTK_SWITCH(obj)) != FALSE;
          run_plugin_action_async(
              c->st, GTK_WIDGET(obj), on ? "enable" : "disable", c->plugin_id,
              on ? c->st->ctx->tr("Extension enabled", "已启用扩展")
                 : c->st->ctx->tr("Extension disabled", "已禁用扩展"),
              c->st->ctx->tr("Action failed: ", "操作失败："),
              /*rebuild_dev_modules=*/true);
        }),
        sw_ctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
        static_cast<GConnectFlags>(0));
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), sw);

    // Detail Row 1: Permissions & UI Locations.
    {
      GtkWidget* cap_row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(cap_row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(cap_row),
          st->ctx->tr("Permissions & UI Locations", "权限与界面位置"));
      const std::string caps =
          join_csv(entry.capabilities, st->ctx->tr("None", "无"));
      std::vector<std::string> friendly_slots;
      for (const auto& sl : entry.mounted_slots) {
        const std::string lbl = friendly_slot_label(st->ctx, sl);
        if (std::find(friendly_slots.begin(), friendly_slots.end(), lbl) ==
            friendly_slots.end()) {
          friendly_slots.push_back(lbl);
        }
      }
      const std::string slots =
          join_csv(friendly_slots, st->ctx->tr("None", "无"));
      const std::string sub_txt =
          std::string(st->ctx->tr("Permissions: ", "权限：")) + caps + "\n" +
          st->ctx->tr("UI locations: ", "显示位置：") + slots;
      adw_action_row_set_subtitle(ADW_ACTION_ROW(cap_row), sub_txt.c_str());
      adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), cap_row);
    }

    // Detail Row 2: Runtime Info.
    {
      GtkWidget* rt_row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(rt_row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(rt_row),
          st->ctx->tr("Runtime Info", "运行信息"));
      char stats_buf[256];
      std::snprintf(
          stats_buf, sizeof(stats_buf),
          st->ctx->tr("PID %u · %s · Memory cap %d MB · Crashes: %d",
                      "PID %u · %s · 内存上限 %d MB · 崩溃 %d 次"),
          entry.pid,
          entry.deelevated ? st->ctx->tr("Isolated process", "独立隔离进程")
                           : st->ctx->tr("Standard process", "常规进程"),
          entry.max_memory_mb, entry.crash_count);
      std::string meta = stats_buf;
      if (!entry.author.empty())
        meta += std::string(" · ") + entry.author;
      adw_action_row_set_subtitle(ADW_ACTION_ROW(rt_row), meta.c_str());
      adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), rt_row);
    }

    // Detail Row 2.5: Explicit per-plugin DEV access grant (only for plugins declaring "dev" / "dev:*").
    if (entry.declares_dev) {
      GtkWidget* dev_row = adw_switch_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(dev_row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(dev_row),
          st->ctx->tr("Allow DEV Access", "允许使用 DEV 接口"));
      adw_action_row_set_subtitle(
          ADW_ACTION_ROW(dev_row),
          st->ctx->config.developer_mode
              ? st->ctx->tr("Allow this extension to adjust shell styles or run its bundled DEV modules",
                            "允许此扩展通过调试接口调整界面样式或运行其附带的 DEV 模块")
              : st->ctx->tr("Enable Developer Mode in Multitasking first",
                            "需先在「多任务与桌面」中开启开发者模式"));
      g_object_set_data(G_OBJECT(dev_row), "winome-syncing", GINT_TO_POINTER(1));
      adw_switch_row_set_active(ADW_SWITCH_ROW(dev_row),
                                entry.dev_allowed ? TRUE : FALSE);
      g_object_set_data(G_OBJECT(dev_row), "winome-syncing", nullptr);
      auto* dctx = new ActionCtx{st, "", entry.id, ""};
      g_signal_connect_data(
          dev_row, "notify::active",
          G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
            if (g_object_get_data(obj, "winome-syncing") != nullptr)
              return;
            auto* c = static_cast<ActionCtx*>(ud);
            if (!c || !c->st || !c->st->ctx) return;
            const bool allow =
                adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
            run_plugin_action_async(
                c->st, GTK_WIDGET(obj), allow ? "dev_allow" : "dev_revoke",
                c->plugin_id,
                allow ? c->st->ctx->tr("DEV access enabled for this extension",
                                       "已允许此扩展使用 DEV 接口")
                      : c->st->ctx->tr("DEV access turned off",
                                       "已关闭此扩展的 DEV 接口权限"),
                "", /*rebuild_dev_modules=*/true);
          }),
          dctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
          static_cast<GConnectFlags>(0));
      adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), dev_row);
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
          G_CALLBACK(+[](GtkButton* btn, gpointer ud) {
            auto* c = static_cast<ActionCtx*>(ud);
            if (!c || !c->st || !c->st->ctx) return;
            run_plugin_action_async(
                c->st, GTK_WIDGET(btn), c->op, c->plugin_id,
                c->st->ctx->tr("Extension restarted", "扩展已重启"), "",
                /*rebuild_dev_modules=*/false);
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
  bool is_dev_mod = false;
  std::string err;
  if (!install_extension_from_folder(picked, fs::u8path(st->plugins_dir_utf8),
                                     &installed_id, &is_dev_mod, &err)) {
    if (st->ctx->show_toast) {
      st->ctx->show_toast(
          std::string(st->ctx->tr("Import failed: ", "导入失败：")) + err);
    }
    return;
  }
  st->settle_retries = 0;
  bool via_ipc = false;
  request_plugin_action(&st->ctx->config, "reload", "", &via_ipc, &err);
  request_dev_module_action("reload", "", &via_ipc, &err);
  if (st->ctx->show_toast) {
    const char* prefix =
        is_dev_mod
            ? st->ctx->tr("Installed DEV module: ", "已安装 DEV 模块：")
            : st->ctx->tr("Installed extension: ", "已安装扩展：");
    st->ctx->show_toast(std::string(prefix) + installed_id);
  }
  rebuild_extensions_list(st);
  rebuild_dev_modules_list(st);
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
  bool is_dev_mod = false;
  bool ok = extract_zip_safely(zip_path, staging, &err);
  if (ok) {
    ok = install_extension_from_folder(
        staging, fs::u8path(st->plugins_dir_utf8), &installed_id, &is_dev_mod,
        &err);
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
  st->settle_retries = 0;
  bool via_ipc = false;
  request_plugin_action(&st->ctx->config, "reload", "", &via_ipc, &err);
  request_dev_module_action("reload", "", &via_ipc, &err);
  if (st->ctx->show_toast) {
    const char* prefix =
        is_dev_mod
            ? st->ctx->tr("Installed DEV module: ", "已安装 DEV 模块：")
            : st->ctx->tr("Installed extension: ", "已安装扩展：");
    st->ctx->show_toast(std::string(prefix) + installed_id);
  }
  rebuild_extensions_list(st);
  rebuild_dev_modules_list(st);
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
      ctx->tr("Extensions", "扩展"));
  adw_preferences_group_set_description(
      ADW_PREFERENCES_GROUP(hdr_group),
      ctx->tr("Manage installed WINOME extensions. Extensions run in isolated "
              "processes and can add features to the top bar, quick settings, "
              "search, or settings.",
              "管理已安装的 WINOME 扩展。每个扩展都在独立进程中运行，可向顶栏、控制中心、搜索或设置添加功能。"));

  st->status_row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(st->status_row), FALSE);
  adw_preferences_row_set_title(
      ADW_PREFERENCES_ROW(st->status_row),
      ctx->tr("Status", "运行状态"));
  adw_action_row_add_prefix(
      ADW_ACTION_ROW(st->status_row),
      gtk_image_new_from_icon_name("application-x-addon-symbolic"));

  GtkWidget* reload_btn = gtk_button_new_with_label(ctx->tr("Reload", "重载"));
  gtk_widget_set_valign(reload_btn, GTK_ALIGN_CENTER);
  g_signal_connect(
      reload_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ExtensionsPanelState*>(ud);
        s->settle_retries = 0;
        bool via_ipc = false;
        std::string err;
        request_plugin_action(&s->ctx->config, "reload", "", &via_ipc, &err);
        request_dev_module_action("reload", "", &via_ipc, &err);
        rebuild_extensions_list(s);
        rebuild_dev_modules_list(s);
        if (s->ctx->show_toast) {
          s->ctx->show_toast(
              via_ipc ? s->ctx->tr("Extensions & DEV modules reloaded",
                                   "已重载扩展与 DEV 模块")
                      : s->ctx->tr("Rescanned local plugins folder",
                                   "已重新扫描本地插件目录"));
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
      ctx->tr("Install Extension or DEV Module", "安装扩展或 DEV 模块"));
  adw_action_row_set_subtitle(
      ADW_ACTION_ROW(import_row),
      ctx->tr("Import a local folder or .zip package, or open the plugins folder directly",
              "选择本地文件夹或 .zip 压缩包导入，或打开插件目录手动管理"));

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

  // --- Group 3: DEV Modules ---
  st->modules_group = adw_preferences_group_new();
  adw_preferences_group_set_title(
      ADW_PREFERENCES_GROUP(st->modules_group),
      ctx->tr("DEV Modules", "DEV 模块"));
  adw_preferences_group_set_description(
      ADW_PREFERENCES_GROUP(st->modules_group),
      ctx->tr("Saved DEV command presets runnable in Developer Mode, either "
              "standalone or bundled with an extension. Disabled modules never run.",
              "保存在本地的 DEV 命令脚本，可在开发者模式下手动或按触发条件运行。可独立使用，也可随扩展一起提供；禁用后不会执行。"));

  GtkWidget* mod_hdr_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget* new_mod_btn =
      gtk_button_new_with_label(ctx->tr("New Module…", "新建模块…"));
  gtk_widget_add_css_class(new_mod_btn, "flat");
  g_signal_connect(new_mod_btn, "clicked",
                   G_CALLBACK(on_new_standalone_mod_clicked), st);
  gtk_box_append(GTK_BOX(mod_hdr_box), new_mod_btn);

  GtkWidget* mod_dir_btn =
      gtk_button_new_from_icon_name("folder-open-symbolic");
  gtk_widget_add_css_class(mod_dir_btn, "flat");
  gtk_widget_set_tooltip_text(
      mod_dir_btn, ctx->tr("Open Plugins Folder", "打开插件目录"));
  g_signal_connect(
      mod_dir_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ExtensionsPanelState*>(ud);
        if (!s->modules_dir_utf8.empty()) {
          const std::wstring wdir = utf8_to_wide_ext(s->modules_dir_utf8);
          CreateDirectoryW(wdir.c_str(), nullptr);
          ShellExecuteW(nullptr, L"open", wdir.c_str(), nullptr, nullptr,
                        SW_SHOWNORMAL);
        }
      }),
      st);
  gtk_box_append(GTK_BOX(mod_hdr_box), mod_dir_btn);
  adw_preferences_group_set_header_suffix(
      ADW_PREFERENCES_GROUP(st->modules_group), mod_hdr_box);
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(st->modules_group));

  rebuild_extensions_list(st);
  rebuild_dev_modules_list(st);
  return page;
}

namespace {
void rebuild_dev_modules_list(ExtensionsPanelState* st) {
  if (st == nullptr || st->modules_group == nullptr)
    return;
  for (GtkWidget* r : st->module_rows)
    adw_preferences_group_remove(ADW_PREFERENCES_GROUP(st->modules_group), r);
  st->module_rows.clear();

  DevModulesSnapshot snap;
  query_dev_modules_list(st->ctx->config, &snap);
  st->modules_dir_utf8 = snap.modules_dir_utf8;

  if (snap.modules.empty()) {
    GtkWidget* empty = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(empty), FALSE);
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(empty),
        st->ctx->tr("No DEV Modules", "尚无 DEV 模块"));
    const std::string hint =
        std::string(st->ctx->tr("Click 'New Module…' or import a module folder / .zip",
                                "点击右上角「新建模块…」，或导入模块文件夹 / .zip"));
    adw_action_row_set_subtitle(ADW_ACTION_ROW(empty), hint.c_str());
    adw_action_row_add_prefix(
        ADW_ACTION_ROW(empty),
        gtk_image_new_from_icon_name("utilities-terminal-symbolic"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(st->modules_group), empty);
    st->module_rows.push_back(empty);
    return;
  }

  for (const auto& entry : snap.modules) {
    GtkWidget* exp = adw_expander_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(exp), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(exp),
                                  entry.spec.name.c_str());

    const bool standalone = entry.spec.owner_plugin.empty();
    std::string sub =
        standalone
            ? std::string(st->ctx->tr("Standalone", "独立模块"))
            : (std::string(st->ctx->tr("From: ", "来自扩展：")) +
               entry.spec.owner_plugin);
    sub += " · ";
    sub += friendly_trigger_label(st->ctx, entry.spec.trigger);
    if (!entry.spec.description.empty())
      sub += "\n" + entry.spec.description;
    if (!entry.last_error.empty())
      sub += "\n" + entry.last_error;
    adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(exp), sub.c_str());
    adw_expander_row_add_prefix(
        ADW_EXPANDER_ROW(exp),
        gtk_image_new_from_icon_name(
            standalone ? "utilities-terminal-symbolic"
                       : "application-x-addon-symbolic"));

    // Ownership & active status badges.
    if (entry.active) {
      GtkWidget* act_badge = gtk_label_new(st->ctx->tr("Active", "已生效"));
      gtk_widget_add_css_class(act_badge, "caption");
      gtk_widget_add_css_class(act_badge, "success");
      gtk_widget_set_valign(act_badge, GTK_ALIGN_CENTER);
      adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), act_badge);
    }
    GtkWidget* badge = gtk_label_new(
        standalone ? st->ctx->tr("Standalone", "独立")
                   : st->ctx->tr("Extension", "扩展附带"));
    gtk_widget_add_css_class(badge, "caption");
    gtk_widget_add_css_class(badge, standalone ? "accent" : "dim-label");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), badge);

    // Stop / clear button when currently active.
    if (entry.active) {
      GtkWidget* stop_btn =
          gtk_button_new_from_icon_name("media-playback-stop-symbolic");
      gtk_widget_add_css_class(stop_btn, "flat");
      gtk_widget_set_valign(stop_btn, GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text(
          stop_btn, st->ctx->tr("Stop & Clear Effects", "停止并清理效果"));
      gtk_widget_set_sensitive(stop_btn, snap.via_ipc);
      auto* stop_ctx = new ActionCtx{st, "stop", entry.spec.id, ""};
      g_signal_connect_data(
          stop_btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* c = static_cast<ActionCtx*>(ud);
            if (!c) return;
            bool via_ipc = false;
            std::string err;
            const bool ok =
                request_dev_module_action("stop", c->plugin_id, &via_ipc, &err);
            if (c->st->ctx->show_toast) {
              c->st->ctx->show_toast(
                  ok ? c->st->ctx->tr("DEV module stopped & cleared",
                                      "已停止并清理 DEV 模块效果")
                     : err);
            }
            rebuild_dev_modules_list(c->st);
          }),
          stop_ctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
          static_cast<GConnectFlags>(0));
      adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), stop_btn);
    }

    // Run button (always runnable manually by the user whenever Developer Mode & module are enabled).
    GtkWidget* run_btn =
        gtk_button_new_from_icon_name("media-playback-start-symbolic");
    gtk_widget_add_css_class(run_btn, "flat");
    gtk_widget_set_valign(run_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(
        run_btn, st->ctx->tr("Run Now", "手动执行"));
    gtk_widget_set_sensitive(
        run_btn, snap.via_ipc && snap.developer_mode && entry.spec.enabled);
    auto* rctx = new ActionCtx{st, "run", entry.spec.id, ""};
    g_signal_connect_data(
        run_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* c = static_cast<ActionCtx*>(ud);
          if (!c) return;
          bool via_ipc = false;
          std::string err;
          const bool ok =
              request_dev_module_action("run", c->plugin_id, &via_ipc, &err);
          if (c->st->ctx->show_toast) {
            c->st->ctx->show_toast(
                ok ? c->st->ctx->tr("DEV module executed", "已执行 DEV 模块")
                   : err);
          }
          rebuild_dev_modules_list(c->st);
        }),
        rctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
        static_cast<GConnectFlags>(0));
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), run_btn);

    // Enable / Disable switch.
    GtkWidget* sw = gtk_switch_new();
    gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
    g_object_set_data(G_OBJECT(sw), "winome-syncing", GINT_TO_POINTER(1));
    gtk_switch_set_active(GTK_SWITCH(sw), entry.spec.enabled ? TRUE : FALSE);
    g_object_set_data(G_OBJECT(sw), "winome-syncing", nullptr);
    auto* sctx = new ActionCtx{st, "", entry.spec.id, ""};
    g_signal_connect_data(
        sw, "notify::active",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
          if (g_object_get_data(obj, "winome-syncing") != nullptr) return;
          auto* c = static_cast<ActionCtx*>(ud);
          if (!c) return;
          const bool on = gtk_switch_get_active(GTK_SWITCH(obj)) != FALSE;
          bool via_ipc = false;
          std::string err;
          request_dev_module_action(on ? "enable" : "disable", c->plugin_id,
                                    &via_ipc, &err);
          rebuild_dev_modules_list(c->st);
        }),
        sctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
        static_cast<GConnectFlags>(0));
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(exp), sw);

    // Detail row: commands summary & Delete button.
    GtkWidget* det = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(det), FALSE);
    char det_title[160];
    std::snprintf(
        det_title, sizeof(det_title),
        st->ctx->tr("%zu command(s) · %zu cleanup · Runs: %llu",
                    "%zu 条命令 · %zu 条清理命令 · 执行次数：%llu"),
        entry.spec.commands.size(), entry.spec.cleanup_commands.size(),
        static_cast<unsigned long long>(entry.run_count));
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(det), det_title);
    std::string preview =
        join_csv(entry.spec.commands, st->ctx->tr("(empty)", "（空）"));
    if (!entry.spec.source_path_utf8.empty())
      preview += "\n" + entry.spec.source_path_utf8;
    adw_action_row_set_subtitle(ADW_ACTION_ROW(det), preview.c_str());

    GtkWidget* del_btn = gtk_button_new_from_icon_name("user-trash-symbolic");
    gtk_widget_add_css_class(del_btn, "destructive-action");
    gtk_widget_set_valign(del_btn, GTK_ALIGN_CENTER);
    auto* dctx = new ActionCtx{st, "delete", entry.spec.id, ""};
    g_signal_connect_data(
        del_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* c = static_cast<ActionCtx*>(ud);
          if (!c) return;
          bool via_ipc = false;
          std::string err;
          request_dev_module_action("delete", c->plugin_id, &via_ipc, &err);
          rebuild_dev_modules_list(c->st);
        }),
        dctx, [](gpointer p, GClosure*) { delete static_cast<ActionCtx*>(p); },
        static_cast<GConnectFlags>(0));
    adw_action_row_add_suffix(ADW_ACTION_ROW(det), del_btn);
    adw_expander_row_add_row(ADW_EXPANDER_ROW(exp), det);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(st->modules_group), exp);
    st->module_rows.push_back(exp);
  }
}
}  // namespace

}  // namespace winome::settings
