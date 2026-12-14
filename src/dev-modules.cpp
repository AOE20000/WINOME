// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Runtime execution & lifecycle manager for decoupled disk DEV modules.
// Standalone modules (owner_plugin == "") operate independently of plugins;
// plugin-created modules automatically bind to owner_plugin and clean up
// whenever that plugin stops, crashes, or is disabled.

#include "dev-modules.h"

#include "config.h"
#include "debug-runtime.h"

#include <windows.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace winome {
namespace {

struct DevModuleRecord {
  DevModuleSpec spec;
  DevModuleRuntimeStatus status;
};

std::mutex g_dm_mu;
std::vector<DevModuleRecord> g_modules;
DevShellOpCallback g_shell_cb;
bool g_dm_initialized = false;

void append_json_str_rt(const std::string& s, std::string* out) {
  out->push_back('"');
  for (unsigned char ch : s) {
    switch (ch) {
      case '"':  *out += "\\\""; break;
      case '\\': *out += "\\\\"; break;
      case '\b': *out += "\\b"; break;
      case '\f': *out += "\\f"; break;
      case '\n': *out += "\\n"; break;
      case '\r': *out += "\\r"; break;
      case '\t': *out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
          *out += buf;
        } else {
          out->push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out->push_back('"');
}

std::string wide_to_utf8_rt(const std::wstring& w) {
  if (w.empty())
    return {};
  const int n = WideCharToMultiByte(
      CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
      nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                      out.data(), n, nullptr, nullptr);
  return out;
}

bool compile_module_ops(const std::vector<std::string>& lines,
                        const std::string& module_id,
                        std::vector<DevOpRequest>* out_ops,
                        std::string* out_err) {
  out_ops->clear();
  const std::string layer_prefix = "module:" + module_id + ":";
  for (const auto& raw : lines) {
    std::string trimmed = raw;
    while (!trimmed.empty() &&
           (trimmed.front() == ' ' || trimmed.front() == '\t')) {
      trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() &&
           (trimmed.back() == ' ' || trimmed.back() == '\t' ||
            trimmed.back() == '\r')) {
      trimmed.pop_back();
    }
    if (trimmed.empty() || trimmed[0] == '#')
      continue;
    DevOpRequest req;
    std::string perr;
    if (!dev_parse_op_shorthand(trimmed, &req, &perr)) {
      if (out_err) *out_err = "invalid command '" + trimmed + "': " + perr;
      return false;
    }
    // Automatically namespace gtk.css layers created by a DEV module so
    // cleanup on module disable / plugin stop is 100% isolated and lossless!
    if (req.op == "gtk.css") {
      auto it = req.args.find("layer");
      if (it == req.args.end() || it->second.empty()) {
        req.args["layer"] = layer_prefix + "default";
      } else if (it->second.rfind(layer_prefix, 0) != 0) {
        it->second = layer_prefix + it->second;
      }
    }
    out_ops->push_back(std::move(req));
  }
  return true;
}

void cleanup_module_effects(const DevModuleSpec& spec,
                            const DevShellOpCallback& shell_cb) {
  // Always remove any in-memory CSS layers owned by this module.
  dev_style_remove_by_prefix("module:" + spec.id + ":");

  if (!spec.cleanup_commands.empty() && get_config().developer_mode &&
      !is_safe_mode()) {
    std::vector<DevOpRequest> ops;
    std::string err;
    if (compile_module_ops(spec.cleanup_commands, spec.id, &ops, &err) &&
        !ops.empty()) {
      (void)dev_channel_exec_batch(ops, false, "", false, shell_cb, true);
    }
  }
}

bool is_plugin_dev_allowed_in_config(const std::string& plugin_id) {
  if (plugin_id.empty())
    return true;  // standalone module
  const auto& allowed = get_config().dev_allowed_plugins;
  return std::find(allowed.begin(), allowed.end(), plugin_id) != allowed.end();
}

}  // namespace

void dev_modules_init(DevShellOpCallback shell_cb) {
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    g_shell_cb = std::move(shell_cb);
    g_dm_initialized = true;
  }
  dev_modules_reload(nullptr);
  if (get_config().developer_mode && !is_safe_mode())
    dev_modules_fire_trigger("startup");
}

void dev_modules_shutdown() {
  std::vector<DevModuleSpec> active_specs;
  DevShellOpCallback cb;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    for (auto& m : g_modules) {
      if (m.status.active) {
        active_specs.push_back(m.spec);
        m.status.active = false;
      }
    }
    g_modules.clear();
    g_dm_initialized = false;
  }
  for (const auto& s : active_specs)
    cleanup_module_effects(s, cb);
}

bool dev_modules_reload(std::string* out_err) {
  if (out_err) out_err->clear();
  std::vector<std::string> scan_errors;
  auto specs = dev_modules_scan_disk({}, &scan_errors);
  for (const auto& e : scan_errors)
    debug_append_log("dev-modules", "scan error: " + e);

  std::lock_guard<std::mutex> lk(g_dm_mu);
  std::vector<DevModuleRecord> next;
  next.reserve(specs.size());
  for (auto& s : specs) {
    DevModuleRecord rec;
    rec.spec = std::move(s);
    for (const auto& old : g_modules) {
      if (old.spec.id == rec.spec.id) {
        rec.status = old.status;
        break;
      }
    }
    next.push_back(std::move(rec));
  }
  g_modules = std::move(next);
  return true;
}

std::string dev_modules_list_json() {
  std::lock_guard<std::mutex> lk(g_dm_mu);
  std::string out = "{\"developer_mode\":";
  out += (get_config().developer_mode ? "true" : "false");
  out += ",\"modules_dir\":";
  append_json_str_rt(wide_to_utf8_rt(dev_modules_directory()), &out);
  out += ",\"modules\":[";
  for (size_t i = 0; i < g_modules.size(); ++i) {
    const auto& m = g_modules[i];
    if (i > 0) out.push_back(',');
    out += "{\"id\":";
    append_json_str_rt(m.spec.id, &out);
    out += ",\"name\":";
    append_json_str_rt(m.spec.name, &out);
    out += ",\"description\":";
    append_json_str_rt(m.spec.description, &out);
    out += ",\"owner_plugin\":";
    append_json_str_rt(m.spec.owner_plugin, &out);
    out += ",\"standalone\":";
    out += (m.spec.owner_plugin.empty() ? "true" : "false");
    out += ",\"bundled_in_plugin\":";
    out += (m.spec.bundled_in_plugin ? "true" : "false");
    out += ",\"source_path\":";
    append_json_str_rt(m.spec.source_path_utf8, &out);
    out += ",\"trigger\":";
    append_json_str_rt(m.spec.trigger, &out);
    out += ",\"enabled\":";
    out += (m.spec.enabled ? "true" : "false");
    out += ",\"active\":";
    out += (m.status.active ? "true" : "false");
    out += ",\"run_count\":" + std::to_string(m.status.run_count);
    out += ",\"last_error\":";
    append_json_str_rt(m.status.last_error, &out);
    out += ",\"commands\":[";
    for (size_t j = 0; j < m.spec.commands.size(); ++j) {
      if (j > 0) out.push_back(',');
      append_json_str_rt(m.spec.commands[j], &out);
    }
    out += "],\"cleanup_commands\":[";
    for (size_t j = 0; j < m.spec.cleanup_commands.size(); ++j) {
      if (j > 0) out.push_back(',');
      append_json_str_rt(m.spec.cleanup_commands[j], &out);
    }
    out += "]}";
  }
  out += "]}";
  return out;
}

bool dev_modules_save_and_reload(const DevModuleSpec& spec_in,
                                 const std::string& enforced_owner_plugin,
                                 std::string* out_err) {
  DevModuleSpec spec = spec_in;
  if (!is_safe_dev_module_id(spec.id)) {
    if (out_err) *out_err = "invalid dev module id";
    return false;
  }
  if (!is_valid_dev_module_trigger(spec.trigger))
    spec.trigger = "manual";
  if (spec.name.empty())
    spec.name = spec.id;

  // Enforce automatic binding when created by a plugin, prevent plugins from
  // overwriting standalone/other-plugin modules, and never let a plugin re-enable
  // a module that the user explicitly disabled in Settings.
  if (!enforced_owner_plugin.empty()) {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    for (const auto& existing : g_modules) {
      if (existing.spec.id == spec.id) {
        if (existing.spec.owner_plugin != enforced_owner_plugin) {
          if (out_err) {
            *out_err = "module id already owned by " +
                       (existing.spec.owner_plugin.empty()
                            ? std::string("standalone")
                            : existing.spec.owner_plugin);
          }
          return false;
        }
        if (!existing.spec.enabled)
          spec.enabled = false;
      }
    }
    spec.owner_plugin = enforced_owner_plugin;
  }

  // Validate commands syntax before committing to disk.
  std::vector<DevOpRequest> dummy_ops;
  if (!compile_module_ops(spec.commands, spec.id, &dummy_ops, out_err) ||
      !compile_module_ops(spec.cleanup_commands, spec.id, &dummy_ops, out_err)) {
    return false;
  }

  if (!dev_module_save_to_disk(spec, out_err))
    return false;
  dev_modules_reload(nullptr);
  debug_append_log("dev-modules",
                   "saved module '" + spec.id + "' (owner=" +
                       (spec.owner_plugin.empty() ? "standalone"
                                                  : spec.owner_plugin) +
                       ")");
  return true;
}

bool dev_modules_run(const std::string& module_id,
                     const std::string& enforced_owner_plugin,
                     std::string* out_result_json,
                     std::string* out_err) {
  if (!get_config().developer_mode || is_safe_mode()) {
    if (out_err) *out_err = "dev modules require developer_mode=true";
    return false;
  }

  DevModuleSpec spec;
  DevShellOpCallback cb;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    bool found = false;
    for (const auto& m : g_modules) {
      if (m.spec.id == module_id) {
        spec = m.spec;
        found = true;
        break;
      }
    }
    if (!found) {
      if (out_err) *out_err = "unknown dev module: " + module_id;
      return false;
    }
  }

  if (!enforced_owner_plugin.empty() &&
      spec.owner_plugin != enforced_owner_plugin) {
    if (out_err) *out_err = "module is not bound to calling plugin";
    return false;
  }
  // Security invariant: disabled modules MUST NEVER run (even if invoked by their owner plugin).
  if (!spec.enabled) {
    if (out_err) *out_err = "dev module is disabled by user";
    return false;
  }
  // Plugin-initiated runs require the associated plugin to have DEV access.
  // Explicit user-initiated manual runs (enforced_owner_plugin.empty(), e.g.
  // clicking Run in Settings) are allowed whenever Developer Mode is ON and
  // the module itself is enabled, even if the plugin's own DEV access is off.
  if (!enforced_owner_plugin.empty() &&
      !is_plugin_dev_allowed_in_config(enforced_owner_plugin)) {
    if (out_err) *out_err = "bound plugin does not have DEV permission";
    return false;
  }

  std::vector<DevOpRequest> ops;
  std::string compile_err;
  if (!compile_module_ops(spec.commands, spec.id, &ops, &compile_err)) {
    {
      std::lock_guard<std::mutex> lk(g_dm_mu);
      for (auto& m : g_modules) {
        if (m.spec.id == module_id) {
          m.status.last_error = compile_err;
          break;
        }
      }
    }
    if (out_err) *out_err = compile_err;
    return false;
  }

  std::string batch_json = "{\"ok\":true,\"result\":{\"executed\":0}}";
  bool ok = true;
  if (!ops.empty()) {
    batch_json = dev_channel_exec_batch(ops, false, "", true, cb, false);
    ok = (batch_json.find("\"ok\":true") != std::string::npos);
  }

  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    for (auto& m : g_modules) {
      if (m.spec.id == module_id) {
        m.status.run_count += 1;
        m.status.active = ok;
        m.status.last_error = ok ? "" : "batch execution returned error";
        break;
      }
    }
  }
  debug_append_log("dev-modules",
                   "ran module '" + module_id + "' (owner=" +
                       (spec.owner_plugin.empty() ? "standalone"
                                                  : spec.owner_plugin) +
                       ", ok=" + (ok ? "true" : "false") + ")");
  if (out_result_json)
    *out_result_json = std::move(batch_json);
  if (!ok && out_err)
    *out_err = "dev module execution failed";
  return ok;
}

bool dev_modules_stop(const std::string& module_id,
                      const std::string& enforced_owner_plugin,
                      std::string* out_err) {
  DevModuleSpec spec;
  DevShellOpCallback cb;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    bool found = false;
    for (auto& m : g_modules) {
      if (m.spec.id == module_id) {
        if (!enforced_owner_plugin.empty() &&
            m.spec.owner_plugin != enforced_owner_plugin) {
          if (out_err) *out_err = "module not owned by calling plugin";
          return false;
        }
        m.status.active = false;
        spec = m.spec;
        found = true;
        break;
      }
    }
    if (!found) {
      if (out_err) *out_err = "unknown dev module: " + module_id;
      return false;
    }
  }
  cleanup_module_effects(spec, cb);
  return true;
}

bool dev_modules_set_enabled(const std::string& module_id,
                             bool enabled,
                             const std::string& enforced_owner_plugin,
                             std::string* out_err) {
  DevModuleSpec spec;
  DevShellOpCallback cb;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    bool found = false;
    for (auto& m : g_modules) {
      if (m.spec.id == module_id) {
        if (!enforced_owner_plugin.empty() &&
            m.spec.owner_plugin != enforced_owner_plugin) {
          if (out_err) *out_err = "module not owned by calling plugin";
          return false;
        }
        m.spec.enabled = enabled;
        if (!enabled)
          m.status.active = false;
        spec = m.spec;
        found = true;
        break;
      }
    }
    if (!found) {
      if (out_err) *out_err = "unknown dev module: " + module_id;
      return false;
    }
  }
  if (!dev_module_save_to_disk(spec, out_err))
    return false;
  if (!enabled)
    cleanup_module_effects(spec, cb);
  return true;
}

bool dev_modules_delete(const std::string& module_id,
                        const std::string& enforced_owner_plugin,
                        std::string* out_err) {
  DevModuleSpec spec;
  DevShellOpCallback cb;
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    for (auto it = g_modules.begin(); it != g_modules.end(); ++it) {
      if (it->spec.id == module_id) {
        if (!enforced_owner_plugin.empty() &&
            it->spec.owner_plugin != enforced_owner_plugin) {
          if (out_err) *out_err = "module not owned by calling plugin";
          return false;
        }
        spec = it->spec;
        g_modules.erase(it);
        found = true;
        break;
      }
    }
  }
  if (found)
    cleanup_module_effects(spec, cb);
  return dev_module_delete_from_disk(
      module_id, out_err, {}, spec.source_path_utf8,
      spec.owner_plugin.empty() && !spec.bundled_in_plugin);
}

void dev_modules_fire_trigger(const std::string& trigger) {
  if (!get_config().developer_mode || is_safe_mode())
    return;
  std::vector<std::string> to_run;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    for (const auto& m : g_modules) {
      if (!m.spec.enabled || m.spec.trigger != trigger)
        continue;
      if (!m.spec.owner_plugin.empty() &&
          !is_plugin_dev_allowed_in_config(m.spec.owner_plugin)) {
        continue;
      }
      to_run.push_back(m.spec.id);
    }
  }
  for (const auto& id : to_run) {
    std::string err;
    (void)dev_modules_run(id, "", nullptr, &err);
  }
}

void dev_modules_on_plugin_stopped(const std::string& plugin_id) {
  if (plugin_id.empty())
    return;
  std::vector<DevModuleSpec> bound;
  DevShellOpCallback cb;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    for (auto& m : g_modules) {
      if (m.spec.owner_plugin == plugin_id) {
        if (m.status.active) {
          bound.push_back(m.spec);
          m.status.active = false;
        } else {
          // Still clear any stray CSS layers tagged with this module.
          bound.push_back(m.spec);
        }
      }
    }
  }
  for (const auto& s : bound)
    cleanup_module_effects(s, cb);
}

void dev_modules_on_plugin_started(const std::string& plugin_id,
                                   bool plugin_dev_authorized) {
  if (plugin_id.empty() || !plugin_dev_authorized ||
      !get_config().developer_mode || is_safe_mode()) {
    return;
  }
  std::vector<std::string> to_run;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    for (const auto& m : g_modules) {
      if (m.spec.owner_plugin == plugin_id && m.spec.enabled &&
          m.spec.trigger == "startup") {
        to_run.push_back(m.spec.id);
      }
    }
  }
  for (const auto& id : to_run) {
    std::string err;
    (void)dev_modules_run(id, plugin_id, nullptr, &err);
  }
}

void dev_modules_on_developer_mode_changed(bool dev_enabled) {
  if (dev_enabled)
    return;
  std::vector<DevModuleSpec> to_clean;
  DevShellOpCallback cb;
  {
    std::lock_guard<std::mutex> lk(g_dm_mu);
    cb = g_shell_cb;
    for (auto& m : g_modules) {
      if (m.status.active) {
        to_clean.push_back(m.spec);
        m.status.active = false;
      }
    }
  }
  for (const auto& s : to_clean)
    cleanup_module_effects(s, cb);
  dev_style_clear_all();
}

}  // namespace winome
