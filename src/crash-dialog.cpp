// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "crash-dialog.h"
#include "diagnostics-export.h"
#include "fonts.h"
#include "fullscreen-watcher.h"
#include "json-lite.h"
#include "shell-touch-compat.h"
#include "ui-scale.h"
#include "win32-string.h"

#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <gtk/gtk.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace winome {
namespace {

constexpr wchar_t kCrashWndClass[] = L"WINOME_CrashRecoveryDialog";
constexpr UINT kDwmDarkModeAttr = 20;
constexpr UINT kDwmWindowCornerAttr = 33;
constexpr UINT kDwmBorderColorAttr = 34;
constexpr DWORD kDwmCornerDoNotRound = 1;
constexpr COLORREF kDwmColorNone = 0xFFFFFFFEu;
constexpr DWORD kDwmCloakedApp = 0x1u;

enum CtrlId : int {
  IDC_STATUS_LABEL = 1001,
  IDC_DETAILS_EDIT = 1002,
  IDC_BTN_RESTORE = 2001,
  IDC_BTN_SAFE_RESTART = 2002,
  IDC_BTN_RESTART = 2003,
  IDC_BTN_OPEN_DIR = 2004,
  IDC_BTN_CLOSE = 2005,
  IDC_BTN_EXPORT_DIAG = 2006,
  IDC_BTN_RECHECK = 2007,
};

void append_json_escaped(const std::string& s, std::string* out) {
  winome::append_json_quoted(s, out);
}

void skip_ws(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
}

bool parse_json_str(const std::string& s, size_t* pos, std::string* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string res;
  while (*pos < s.size()) {
    char ch = s[(*pos)++];
    if (ch == '"') {
      *out = std::move(res);
      return true;
    }
    if (ch == '\\') {
      if (*pos >= s.size())
        return false;
      char esc = s[(*pos)++];
      switch (esc) {
        case '"':  res.push_back('"'); break;
        case '\\': res.push_back('\\'); break;
        case '/':  res.push_back('/'); break;
        case 'b':  res.push_back('\b'); break;
        case 'f':  res.push_back('\f'); break;
        case 'n':  res.push_back('\n'); break;
        case 'r':  res.push_back('\r'); break;
        case 't':  res.push_back('\t'); break;
        default:   res.push_back(esc); break;
      }
    } else {
      res.push_back(ch);
    }
  }
  return false;
}

bool parse_json_bool(const std::string& s, size_t* pos, bool* out) {
  skip_ws(s, pos);
  if (s.compare(*pos, 4, "true") == 0) {
    *pos += 4;
    *out = true;
    return true;
  }
  if (s.compare(*pos, 5, "false") == 0) {
    *pos += 5;
    *out = false;
    return true;
  }
  return false;
}

bool parse_json_int64(const std::string& s, size_t* pos, int64_t* out) {
  skip_ws(s, pos);
  size_t start = *pos;
  if (*pos < s.size() && (s[*pos] == '-' || s[*pos] == '+'))
    ++(*pos);
  size_t d0 = *pos;
  while (*pos < s.size() && std::isdigit(static_cast<unsigned char>(s[*pos])))
    ++(*pos);
  if (*pos == d0)
    return false;
  *out = std::strtoll(s.substr(start, *pos - start).c_str(), nullptr, 10);
  return true;
}

bool skip_json_val(const std::string& s, size_t* pos) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  char c = s[*pos];
  if (c == '"') {
    std::string dummy;
    return parse_json_str(s, pos, &dummy);
  }
  if (c == '{' || c == '[') {
    char open = c;
    char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*pos);
    while (*pos < s.size() && depth > 0) {
      if (s[*pos] == '"') {
        std::string dummy;
        if (!parse_json_str(s, pos, &dummy))
          return false;
        continue;
      }
      if (s[*pos] == open)
        ++depth;
      else if (s[*pos] == close)
        --depth;
      ++(*pos);
    }
    return depth == 0;
  }
  while (*pos < s.size() && s[*pos] != ',' && s[*pos] != '}' &&
         !std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
  return true;
}

bool parse_rect_array(const std::string& raw, size_t* pos, RECT* out_rc) {
  if (pos == nullptr || out_rc == nullptr)
    return false;
  skip_ws(raw, pos);
  if (*pos >= raw.size() || raw[*pos] != '[')
    return false;
  ++(*pos);
  int64_t vals[4]{};
  for (int i = 0; i < 4; ++i) {
    if (!parse_json_int64(raw, pos, &vals[i]))
      return false;
    skip_ws(raw, pos);
    if (i < 3) {
      if (*pos >= raw.size() || raw[*pos] != ',')
        return false;
      ++(*pos);
    }
  }
  skip_ws(raw, pos);
  if (*pos >= raw.size() || raw[*pos] != ']')
    return false;
  ++(*pos);
  out_rc->left = static_cast<LONG>(vals[0]);
  out_rc->top = static_cast<LONG>(vals[1]);
  out_rc->right = static_cast<LONG>(vals[2]);
  out_rc->bottom = static_cast<LONG>(vals[3]);
  return true;
}

void write_json_escaped_cstr(const char* src, char* dst, size_t cap, size_t* idx) {
  if (dst == nullptr || cap == 0 || *idx + 2 >= cap)
    return;
  dst[(*idx)++] = '"';
  if (src != nullptr) {
    for (size_t i = 0; src[i] != '\0' && *idx + 8 < cap; ++i) {
      unsigned char ch = static_cast<unsigned char>(src[i]);
      if (ch == '"' || ch == '\\') {
        dst[(*idx)++] = '\\';
        dst[(*idx)++] = static_cast<char>(ch);
      } else if (ch == '\n') {
        dst[(*idx)++] = '\\';
        dst[(*idx)++] = 'n';
      } else if (ch == '\r') {
        dst[(*idx)++] = '\\';
        dst[(*idx)++] = 'r';
      } else if (ch >= 0x20) {
        dst[(*idx)++] = static_cast<char>(ch);
      }
    }
  }
  dst[(*idx)++] = '"';
}

std::string to_crlf_preview(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 32);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r'))
      out.push_back('\r');
    out.push_back(s[i]);
  }
  return out;
}

bool system_uses_dark_theme() {
  DWORD val = 0;
  DWORD sz = sizeof(val);
  if (RegGetValueW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
          L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val,
          &sz) == ERROR_SUCCESS) {
    return val == 0;
  }
  return true;
}

// ============================================================================
// Live Windows Native UI Audit Prober
// ============================================================================

std::wstring query_process_basename_lower(DWORD pid) {
  if (pid == 0)
    return {};
  HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (hp == nullptr)
    return {};
  wchar_t buf[MAX_PATH * 2]{};
  DWORD len = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
  std::wstring out;
  if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
    std::wstring full(buf, len);
    const size_t slash = full.find_last_of(L"\\/");
    out = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
    for (wchar_t& ch : out)
      ch = static_cast<wchar_t>(towlower(ch));
  }
  CloseHandle(hp);
  return out;
}

bool read_stuck_rects3_autohide(bool* out_autohide) {
  if (out_autohide == nullptr)
    return false;
  BYTE data[64]{};
  DWORD sz = sizeof(data);
  if (RegGetValueW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StuckRects3",
          L"Settings", RRF_RT_REG_BINARY, nullptr, data, &sz) == ERROR_SUCCESS &&
      sz >= 12) {
    *out_autohide = (data[8] & 0x01u) != 0;
    return true;
  }
  return false;
}

bool is_hwnd_on_any_monitor(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  RECT tb{};
  if (!GetWindowRect(hwnd, &tb) || tb.right <= tb.left || tb.bottom <= tb.top)
    return false;
  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return true;
  RECT inter{};
  if (!IntersectRect(&inter, &tb, &mi.rcMonitor))
    return false;
  return (inter.right - inter.left) >= 16 && (inter.bottom - inter.top) >= 8;
}

bool is_hwnd_cloaked_by_app(HWND hwnd) {
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked)))) {
    return (cloaked & kDwmCloakedApp) != 0;
  }
  return false;
}

bool is_hwnd_cloaked_any(HWND hwnd) {
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked)))) {
    return cloaked != 0;
  }
  return false;
}

bool is_hwnd_region_empty(HWND hwnd) {
  RECT rgn_box{};
  return GetWindowRgnBox(hwnd, &rgn_box) == NULLREGION;
}

struct ShellWindowsProbeCtx {
  DWORD self_pid = 0;
  int suppressed_flyouts = 0;
  int suppressed_notifs = 0;
};

BOOL CALLBACK probe_shell_windows_proc(HWND hwnd, LPARAM lp) {
  auto* ctx = reinterpret_cast<ShellWindowsProbeCtx*>(lp);
  if (ctx == nullptr || hwnd == nullptr || !IsWindow(hwnd))
    return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == ctx->self_pid)
    return TRUE;

  wchar_t cls[128]{};
  if (GetClassNameW(hwnd, cls, 128) <= 0)
    return TRUE;

  const bool is_core_wnd = (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0);
  const bool is_xaml_popup = (_wcsicmp(cls, L"Xaml_WindowedPopupClass") == 0);
  const bool is_native_osd = (_wcsicmp(cls, L"NativeHWNDHost") == 0);
  if (!is_core_wnd && !is_xaml_popup && !is_native_osd)
    return TRUE;

  const std::wstring exe = query_process_basename_lower(pid);
  if (exe.empty())
    return TRUE;

  const bool cloaked_app = is_hwnd_cloaked_by_app(hwnd);
  const bool rgn_empty = is_hwnd_region_empty(hwnd);

  if (is_native_osd && exe == L"explorer.exe") {
    if (cloaked_app || rgn_empty)
      ++ctx->suppressed_notifs;
    return TRUE;
  }

  if (exe == L"startmenuexperiencehost.exe" || exe == L"searchhost.exe") {
    if (is_core_wnd) {
      // On Windows 11, closed Start/Search CoreWindows remain WS_VISIBLE=1 with
      // DWM_CLOAKED_SHELL=0x2. If WINOME left them WS_VISIBLE=0 (SW_HIDE),
      // DWM_CLOAKED_APP=0x1, or clipped to NULLREGION, native Start/Search
      // breaks until restored.
      if (!IsWindowVisible(hwnd) || cloaked_app || rgn_empty)
        ++ctx->suppressed_flyouts;
    } else if (cloaked_app || rgn_empty) {
      ++ctx->suppressed_flyouts;
    }
    return TRUE;
  }

  if (exe == L"shellexperiencehost.exe") {
    wchar_t title[128]{};
    GetWindowTextW(hwnd, title, 128);
    const bool is_toast =
        is_core_wnd &&
        (wcsstr(title, L"\u65b0\u901a\u77e5") != nullptr ||  // 新通知
         _wcsicmp(title, L"New notification") == 0 ||
         _wcsicmp(title, L"Notification") == 0);
    if (is_toast) {
      if (cloaked_app || rgn_empty)
        ++ctx->suppressed_notifs;
    } else if (cloaked_app || rgn_empty) {
      ++ctx->suppressed_flyouts;
    }
  }
  return TRUE;
}

std::string build_audit_plain_summary(const NativeUiAuditReport& report,
                                      bool zh) {
  std::string out;
  out += zh ? "--- Windows 原生界面核验结果 ---\n"
            : "--- Windows Native UI Verification ---\n";
  for (const auto& item : report.items) {
    out += item.ok ? "[OK] " : "[!]  ";
    out += item.title;
    out += "\n     ";
    out += zh ? "预期: " : "Expected: ";
    out += item.expected_text;
    out += "   |   ";
    out += zh ? "当前: " : "Actual: ";
    out += item.actual_text;
    out += "\n";
  }
  return out;
}

std::string build_details_utf8(const CrashRecoveryDialogInput& input,
                               const NativeUiAuditReport& audit) {
  const bool zh = input.zh;
  std::string text;
  if (input.mode == RecoveryDialogMode::CrashRecovery) {
    const CrashState& st = input.state;
    char hdr[512];
    std::snprintf(hdr, sizeof(hdr),
                  "%s: %s\n"
                  "%s: %lu (0x%08lX)   |   PID: %lu   |   Safe Mode: %s\n"
                  "%s: %s\n"
                  "%s: %s\n",
                  zh ? "异常原因" : "Reason",
                  st.reason.empty()
                      ? (zh ? "进程异常终止" : "Unexpected termination")
                      : st.reason.c_str(),
                  zh ? "退出/异常码" : "Code",
                  static_cast<unsigned long>(st.exit_code),
                  static_cast<unsigned long>(st.exit_code),
                  static_cast<unsigned long>(st.pid),
                  st.safe_mode ? "true" : "false",
                  zh ? "发生时间(UTC)" : "Timestamp (UTC)",
                  st.timestamp_utc.empty() ? "-" : st.timestamp_utc.c_str(),
                  zh ? "转储文件" : "Minidump",
                  st.minidump_path.empty() ? "-" : st.minidump_path.c_str());
    text += hdr;
    if (!audit.items.empty()) {
      text += "\n";
      text += build_audit_plain_summary(audit, zh);
    }
    if (!st.log_tail.empty()) {
      text += zh ? "\n--- 最近运行日志 ---\n" : "\n--- Recent Log Tail ---\n";
      text += st.log_tail;
    }
  } else {
    text += build_audit_plain_summary(audit, zh);
    if (!input.state.log_tail.empty()) {
      text += zh ? "\n--- 退出前运行日志 ---\n" : "\n--- Recent Shutdown Log ---\n";
      text += input.state.log_tail;
    }
  }
  return text;
}

DiagnosticsExportResult run_diagnostics_export(
    const CrashRecoveryDialogInput& input,
    const NativeUiAuditReport& audit,
    bool restored) {
  DiagnosticsExportOptions opts{};
  opts.data_dir = input.data_dir;
  opts.flush_stdio = false;
  char hdr[1024];
  std::snprintf(
      hdr, sizeof(hdr),
      "Trigger        : %s\n"
      "Reason         : %s\n"
      "Exit/Exc Code  : %lu (0x%08lX)\n"
      "PID            : %lu\n"
      "Timestamp UTC  : %s\n"
      "Minidump Path  : %s\n"
      "Safe Mode      : %s\n"
      "Taskbar Rest.  : %s\n"
      "Audit Mismatch : %d\n\n",
      input.mode == RecoveryDialogMode::PostExitVerify
          ? "Post-Exit Native UI Verification Dialog"
          : "Crash Recovery Dialog",
      input.state.reason.empty() ? "-" : input.state.reason.c_str(),
      static_cast<unsigned long>(input.state.exit_code),
      static_cast<unsigned long>(input.state.exit_code),
      static_cast<unsigned long>(input.state.pid),
      input.state.timestamp_utc.empty() ? "-" : input.state.timestamp_utc.c_str(),
      input.state.minidump_path.empty() ? "-" : input.state.minidump_path.c_str(),
      input.state.safe_mode ? "true" : "false",
      restored ? "true" : "false",
      audit.mismatch_count());
  opts.extra_summary_text = std::string(hdr) + build_audit_plain_summary(audit, false);
  DiagnosticsExportResult res = export_diagnostics_bundle(opts);
  if (res.ok)
    reveal_file_in_explorer(res.zip_path);
  return res;
}

// ============================================================================
// Pure-Win32 Fallback Dialog (used automatically if GTK4 fails)
// ============================================================================

struct Win32DialogRuntime {
  const CrashRecoveryDialogInput* input = nullptr;
  CrashDialogAction action = CrashDialogAction::ExitKeepTaskbar;
  NativeUiAuditReport audit;
  bool restored = false;
  HWND status_hwnd = nullptr;
  HWND details_hwnd = nullptr;
  HFONT font_regular = nullptr;
  HFONT font_bold = nullptr;
  int dpi = 96;
};

int scale_px(int px, int dpi) {
  return MulDiv(px, dpi, 96);
}

std::wstring format_win32_status_text(const Win32DialogRuntime& rt) {
  const bool zh = rt.input->zh;
  const int mismatches = rt.audit.mismatch_count();
  if (rt.input->mode == RecoveryDialogMode::PostExitVerify) {
    if (mismatches == 0) {
      return zh
                 ? L"[\x2713] \u6240\u6709 Windows \u539f\u751f\u754c\u9762\u72b6\u6001\u5df2\u4e0e\u9884\u671f\u8bbe\u7f6e\u4e00\u81f4\u3002"
                 : L"[OK] All Windows native UI states match expected settings.";
    }
    return zh
               ? (L"[!] \u68c0\u6d4b\u5230 " + std::to_wstring(mismatches) +
                  L" \u9879 Windows \u539f\u751f\u754c\u9762\u72b6\u6001\u672a\u8fd8\u539f\uff0c\u8bf7\u70b9\u51fb\u4e0b\u65b9\u6309\u94ae\u4e00\u952e\u6062\u590d\u3002")
               : (L"[!] Detected " + std::to_wstring(mismatches) +
                  L" Windows native UI state mismatch(es). Click Restore below.");
  }
  if (zh) {
    return (rt.restored && mismatches == 0)
               ? L"[\x2713] Windows \u539f\u751f\u4efb\u52a1\u680f\u4e0e\u684c\u9762\u72b6\u6001\u5df2\u81ea\u52a8\u8fd8\u539f\u3002"
               : L"[!] \u68c0\u6d4b\u5230\u90e8\u5206\u539f\u751f\u754c\u9762\u72b6\u6001\u672a\u5b8c\u5168\u8fd8\u539f\uff0c\u8bf7\u70b9\u51fb\u4e0b\u65b9\u300c\u4e00\u952e\u6062\u590d\u300d\u91cd\u8bd5\u3002";
  }
  return (rt.restored && mismatches == 0)
             ? L"[OK] Windows native taskbar and desktop states have been restored."
             : L"[!] Some Windows native UI states are still mismatched. Click 'Restore' below.";
}

LRESULT CALLBACK crash_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  auto* rt = reinterpret_cast<Win32DialogRuntime*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_CREATE: {
      auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
      rt = reinterpret_cast<Win32DialogRuntime*>(cs->lpCreateParams);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(rt));
      const int dpi = rt->dpi;
      const bool zh = rt->input->zh;
      const bool is_verify = (rt->input->mode == RecoveryDialogMode::PostExitVerify);

      BOOL dark = system_uses_dark_theme() ? TRUE : FALSE;
      DwmSetWindowAttribute(hwnd, kDwmDarkModeAttr, &dark, sizeof(dark));

      NONCLIENTMETRICSW ncm{};
      ncm.cbSize = sizeof(ncm);
      if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        ncm.lfMessageFont.lfHeight = -scale_px(13, dpi);
        rt->font_regular = CreateFontIndirectW(&ncm.lfMessageFont);
        ncm.lfMessageFont.lfHeight = -scale_px(14, dpi);
        ncm.lfMessageFont.lfWeight = FW_SEMIBOLD;
        rt->font_bold = CreateFontIndirectW(&ncm.lfMessageFont);
      }

      HINSTANCE inst = cs->hInstance;
      const int pad = scale_px(16, dpi);
      const int w = scale_px(660, dpi);
      const int inner_w = w - 2 * pad;

      std::wstring status_txt = format_win32_status_text(*rt);
      rt->status_hwnd = CreateWindowExW(
          0, L"STATIC", status_txt.c_str(),
          WS_CHILD | WS_VISIBLE,
          pad, pad, inner_w, scale_px(26, dpi),
          hwnd, reinterpret_cast<HMENU>(IDC_STATUS_LABEL), inst, nullptr);
      if (rt->font_bold)
        SendMessageW(rt->status_hwnd, WM_SETFONT,
                     reinterpret_cast<WPARAM>(rt->font_bold), TRUE);

      std::wstring hint_txt;
      if (is_verify) {
        hint_txt = zh
                       ? L"WINOME \u9000\u51fa\u540e\u6838\u9a8c\u5230 Windows \u539f\u751f UI \u4e0e\u9884\u671f\u8bbe\u7f6e\u4e0d\u4e00\u81f4\uff08Win32 \u56de\u9000\u754c\u9762\uff09\uff1a"
                       : L"Post-exit audit detected a Windows native UI mismatch (Win32 fallback UI):";
      } else {
        hint_txt = zh
                       ? L"WINOME \u684c\u9762\u5916\u58f3\u610f\u5916\u9000\u51fa\uff0c\u60a8\u53ef\u4ee5\u4ece\u4e0b\u65b9\u7acb\u5373\u6062\u590d\u684c\u9762\u3001\u5bfc\u51fa\u6392\u969c\u6216\u91cd\u542f\uff1a"
                       : L"WINOME exited unexpectedly. Use the recovery actions below to restore or restart:";
      }
      HWND hint_hwnd = CreateWindowExW(
          0, L"STATIC", hint_txt.c_str(),
          WS_CHILD | WS_VISIBLE,
          pad, scale_px(44, dpi), inner_w, scale_px(22, dpi),
          hwnd, nullptr, inst, nullptr);
      if (rt->font_regular)
        SendMessageW(hint_hwnd, WM_SETFONT,
                     reinterpret_cast<WPARAM>(rt->font_regular), TRUE);

      std::wstring details_txt =
          utf8_to_wide(to_crlf_preview(build_details_utf8(*rt->input, rt->audit)));
      rt->details_hwnd = CreateWindowExW(
          WS_EX_CLIENTEDGE, L"EDIT", details_txt.c_str(),
          WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_LEFT | ES_MULTILINE |
              ES_READONLY | ES_AUTOVSCROLL,
          pad, scale_px(72, dpi), inner_w, scale_px(250, dpi),
          hwnd, reinterpret_cast<HMENU>(IDC_DETAILS_EDIT), inst, nullptr);
      if (rt->font_regular)
        SendMessageW(rt->details_hwnd, WM_SETFONT,
                     reinterpret_cast<WPARAM>(rt->font_regular), TRUE);

      const int btn_h = scale_px(32, dpi);
      const int row1_y = scale_px(336, dpi);
      const int row2_y = scale_px(376, dpi);
      const int col3_w = (inner_w - scale_px(16, dpi)) / 3;

      auto add_btn = [&](int id, const wchar_t* label, int x, int y, int bw) {
        HWND b = CreateWindowExW(
            0, L"BUTTON", label,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            x, y, bw, btn_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)),
            inst, nullptr);
        if (rt->font_regular)
          SendMessageW(b, WM_SETFONT,
                       reinterpret_cast<WPARAM>(rt->font_regular), TRUE);
      };

      add_btn(IDC_BTN_RESTORE,
              zh ? L"\u4e00\u952e\u6062\u590d\u539f\u751f\u754c\u9762" : L"Restore Native UI",
              pad, row1_y, col3_w);
      if (is_verify) {
        add_btn(IDC_BTN_RECHECK,
                zh ? L"\u91cd\u65b0\u6838\u9a8c" : L"Re-check Now",
                pad + col3_w + scale_px(8, dpi), row1_y, col3_w);
      } else {
        add_btn(IDC_BTN_SAFE_RESTART,
                zh ? L"\u5b89\u5168\u6a21\u5f0f\u91cd\u542f (\u7981\u63d2\u4ef6)"
                   : L"Restart Safe Mode",
                pad + col3_w + scale_px(8, dpi), row1_y, col3_w);
      }
      add_btn(IDC_BTN_RESTART,
              zh ? L"\u6b63\u5e38\u91cd\u542f WINOME" : L"Restart WINOME",
              pad + 2 * (col3_w + scale_px(8, dpi)), row1_y, col3_w);

      add_btn(IDC_BTN_EXPORT_DIAG,
              zh ? L"\u5bfc\u51fa\u6392\u969c\u5305 (.zip)" : L"Export Diagnostics",
              pad, row2_y, col3_w);
      add_btn(IDC_BTN_OPEN_DIR,
              zh ? L"\u6253\u5f00\u65e5\u5fd7\u4e0e\u8f6c\u50a8\u76ee\u5f55"
                 : L"Open Logs & Crashes",
              pad + col3_w + scale_px(8, dpi), row2_y, col3_w);
      add_btn(IDC_BTN_CLOSE,
              zh ? L"\u5173\u95ed\uff08\u4fdd\u7559\u539f\u751f\u4efb\u52a1\u680f\uff09"
                 : L"Close (Keep Taskbar)",
              pad + 2 * (col3_w + scale_px(8, dpi)), row2_y, col3_w);
      return 0;
    }
    case WM_COMMAND: {
      if (rt == nullptr)
        break;
      const int id = LOWORD(wParam);
      if (id == IDC_BTN_RESTORE) {
        if (rt->input->on_restore_now != nullptr)
          rt->restored = rt->input->on_restore_now(rt->input->user_data);
        if (rt->input->on_recheck_audit != nullptr)
          rt->audit = rt->input->on_recheck_audit(rt->input->user_data);
        std::wstring status_txt = format_win32_status_text(*rt);
        SetWindowTextW(rt->status_hwnd, status_txt.c_str());
        std::wstring details_txt = utf8_to_wide(
            to_crlf_preview(build_details_utf8(*rt->input, rt->audit)));
        SetWindowTextW(rt->details_hwnd, details_txt.c_str());
        return 0;
      }
      if (id == IDC_BTN_RECHECK) {
        if (rt->input->on_recheck_audit != nullptr)
          rt->audit = rt->input->on_recheck_audit(rt->input->user_data);
        std::wstring status_txt = format_win32_status_text(*rt);
        SetWindowTextW(rt->status_hwnd, status_txt.c_str());
        std::wstring details_txt = utf8_to_wide(
            to_crlf_preview(build_details_utf8(*rt->input, rt->audit)));
        SetWindowTextW(rt->details_hwnd, details_txt.c_str());
        return 0;
      }
      if (id == IDC_BTN_SAFE_RESTART) {
        rt->action = CrashDialogAction::RestartSafeMode;
        DestroyWindow(hwnd);
        return 0;
      }
      if (id == IDC_BTN_RESTART) {
        rt->action = CrashDialogAction::RestartNormal;
        DestroyWindow(hwnd);
        return 0;
      }
      if (id == IDC_BTN_EXPORT_DIAG) {
        const DiagnosticsExportResult res =
            run_diagnostics_export(*rt->input, rt->audit, rt->restored);
        if (res.ok) {
          std::wstring msg =
              rt->input->zh
                  ? (L"[\x2713] \u5df2\u5bfc\u51fa\u6392\u969c\u538b\u7f29\u5305 (" +
                     std::to_wstring(res.file_count) +
                     L" \u4e2a\u6587\u4ef6)\uff0c\u5df2\u5728\u8d44\u6e90\u7ba1\u7406\u5668\u4e2d\u9009\u4e2d\u3002")
                  : (L"[OK] Exported diagnostics zip (" +
                     std::to_wstring(res.file_count) +
                     L" files) and selected it in Explorer.");
          SetWindowTextW(rt->status_hwnd, msg.c_str());
        } else {
          std::wstring msg =
              rt->input->zh
                  ? L"[!] \u5bfc\u51fa\u6392\u969c\u538b\u7f29\u5305\u5931\u8d25\uff0c\u8bf7\u76f4\u63a5\u6253\u5f00\u65e5\u5fd7\u76ee\u5f55\u3002"
                  : L"[!] Failed to export diagnostics zip; use 'Open Logs & Crashes' instead.";
          SetWindowTextW(rt->status_hwnd, msg.c_str());
        }
        return 0;
      }
      if (id == IDC_BTN_OPEN_DIR) {
        if (!rt->input->data_dir.empty()) {
          ShellExecuteW(hwnd, L"open", rt->input->data_dir.c_str(),
                        nullptr, nullptr, SW_SHOWNORMAL);
        }
        return 0;
      }
      if (id == IDC_BTN_CLOSE || id == IDCANCEL) {
        rt->action = CrashDialogAction::ExitKeepTaskbar;
        DestroyWindow(hwnd);
        return 0;
      }
      break;
    }
    case WM_CLOSE:
      if (rt != nullptr)
        rt->action = CrashDialogAction::ExitKeepTaskbar;
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      if (rt != nullptr) {
        if (rt->font_regular) {
          DeleteObject(rt->font_regular);
          rt->font_regular = nullptr;
        }
        if (rt->font_bold) {
          DeleteObject(rt->font_bold);
          rt->font_bold = nullptr;
        }
      }
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

CrashDialogAction show_crash_recovery_dialog_win32(
    const CrashRecoveryDialogInput& input) {
  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = crash_wnd_proc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = LoadIconW(nullptr, IDI_WARNING);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = kCrashWndClass;
  RegisterClassExW(&wc);

  Win32DialogRuntime rt;
  rt.input = &input;
  rt.audit = input.initial_audit;
  rt.restored = input.state.taskbar_restored;
  UINT sys_dpi = 96;
  HDC screen_dc = GetDC(nullptr);
  if (screen_dc != nullptr) {
    sys_dpi = static_cast<UINT>(std::max(96, GetDeviceCaps(screen_dc, LOGPIXELSX)));
    ReleaseDC(nullptr, screen_dc);
  }
  rt.dpi = static_cast<int>(sys_dpi);

  const int client_w = scale_px(660, rt.dpi);
  const int client_h = scale_px(424, rt.dpi);
  RECT wr{0, 0, client_w, client_h};
  const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
  AdjustWindowRectEx(&wr, style, FALSE, WS_EX_TOPMOST);
  const int win_w = wr.right - wr.left;
  const int win_h = wr.bottom - wr.top;

  RECT wa{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
  const int x = wa.left + ((wa.right - wa.left) - win_w) / 2;
  const int y = wa.top + ((wa.bottom - wa.top) - win_h) / 2;

  const bool is_verify = (input.mode == RecoveryDialogMode::PostExitVerify);
  const wchar_t* title =
      is_verify
          ? (input.zh ? L"WINOME Windows \u539f\u751f\u754c\u9762\u6838\u9a8c\u4e0e\u6062\u590d"
                      : L"WINOME Native UI Verification & Recovery")
          : (input.zh ? L"WINOME \u5f02\u5e38\u6062\u590d\u4e0e\u64cd\u4f5c\u7a97\u53e3"
                      : L"WINOME Crash Recovery & Actions");
  HWND hwnd = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_APPWINDOW,
      kCrashWndClass, title, style,
      x, y, win_w, win_h,
      nullptr, nullptr, inst, &rt);
  if (hwnd != nullptr) {
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      if (!IsDialogMessageW(hwnd, &msg)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
    }
  }

  UnregisterClassW(kCrashWndClass, inst);
  return rt.action;
}

// ============================================================================
// Redesigned GTK4 / Adwaita Recovery & Native UI Verification Dialog
// ============================================================================

const char* build_gtk_recovery_css(bool dark) {
  if (dark) {
    return R"CSS(
window.winome-recovery-window {
  background-color: #242424;
  color: #ffffff;
  font-size: 13px;
}
window.winome-recovery-window headerbar.recovery-headerbar {
  background-color: #242424;
  background-image: none;
  border-bottom: none;
  box-shadow: none;
  min-height: 44px;
  padding: 2px 8px;
}
window.winome-recovery-window headerbar.recovery-headerbar .title {
  font-weight: 700;
  font-size: 13.5px;
  color: rgba(255, 255, 255, 0.92);
}
window.winome-recovery-window headerbar.recovery-headerbar windowcontrols button {
  min-width: 24px;
  min-height: 24px;
  padding: 0;
  border-radius: 999px;
  background-color: rgba(255, 255, 255, 0.08);
  background-image: none;
  border: none;
  box-shadow: none;
  color: #ffffff;
}
window.winome-recovery-window headerbar.recovery-headerbar windowcontrols button:hover {
  background-color: rgba(255, 255, 255, 0.16);
}
.recovery-root {
  padding: 4px 24px 22px 24px;
}
.recovery-hero-badge {
  min-width: 44px;
  min-height: 44px;
  border-radius: 999px;
  padding: 10px;
}
.recovery-badge-warn {
  background-color: rgba(245, 194, 17, 0.18);
  color: #f8e45c;
}
.recovery-badge-err {
  background-color: rgba(237, 51, 59, 0.20);
  color: #ff7b72;
}
.recovery-badge-ok {
  background-color: rgba(46, 194, 126, 0.18);
  color: #57e389;
}
.recovery-title {
  font-size: 18px;
  font-weight: 700;
  color: #ffffff;
}
.recovery-subtitle {
  font-size: 12.5px;
  color: rgba(255, 255, 255, 0.68);
}
.recovery-section-title {
  font-size: 13px;
  font-weight: 700;
  color: rgba(255, 255, 255, 0.90);
}
.recovery-boxed-list {
  background-color: #303030;
  border: 1px solid rgba(255, 255, 255, 0.08);
  border-radius: 12px;
}
.recovery-list-row {
  padding: 10px 14px;
}
.recovery-list-row-sep {
  border-top: 1px solid rgba(255, 255, 255, 0.07);
}
.recovery-list-row-mismatch {
  background-color: rgba(245, 194, 17, 0.08);
}
.recovery-row-icon-ok {
  color: #57e389;
}
.recovery-row-icon-warn {
  color: #f8e45c;
}
.recovery-row-title {
  font-size: 13px;
  font-weight: 600;
  color: #ffffff;
}
.recovery-row-detail {
  font-size: 11.5px;
  color: rgba(255, 255, 255, 0.65);
}
.recovery-pill {
  border-radius: 999px;
  padding: 2px 10px;
  font-size: 11.5px;
  font-weight: 700;
}
.recovery-pill-ok {
  background-color: rgba(46, 194, 126, 0.16);
  color: #57e389;
}
.recovery-pill-warn {
  background-color: rgba(245, 194, 17, 0.18);
  color: #f8e45c;
}
.recovery-log-frame {
  background-color: #1c1c1c;
  border: 1px solid rgba(255, 255, 255, 0.08);
  border-radius: 12px;
}
.recovery-log-view, .recovery-log-view text {
  background-color: #1c1c1c;
  color: rgba(255, 255, 255, 0.84);
  font-family: "Cascadia Mono", "Consolas", monospace;
  font-size: 11.5px;
}
.recovery-banner {
  border-radius: 10px;
  padding: 9px 13px;
  font-size: 12.5px;
  font-weight: 600;
}
.recovery-banner-ok {
  background-color: rgba(46, 194, 126, 0.16);
  color: #8ff0a4;
}
.recovery-banner-warn {
  background-color: rgba(245, 194, 17, 0.16);
  color: #f8e45c;
}
button.recovery-btn {
  background-image: none;
  background-color: rgba(255, 255, 255, 0.10);
  color: #ffffff;
  border: none;
  border-radius: 8px;
  padding: 8px 14px;
  min-height: 34px;
  font-weight: 600;
  box-shadow: none;
  text-shadow: none;
  -gtk-icon-shadow: none;
}
button.recovery-btn label,
button.recovery-btn image {
  color: #ffffff;
}
button.recovery-btn:hover {
  background-image: none;
  background-color: rgba(255, 255, 255, 0.16);
}
button.recovery-btn:active {
  background-image: none;
  background-color: rgba(255, 255, 255, 0.22);
}
button.recovery-btn-flat {
  background-image: none;
  background-color: transparent;
  color: rgba(255, 255, 255, 0.86);
  border: none;
  border-radius: 8px;
  padding: 4px 10px;
  min-height: 28px;
  font-size: 12px;
  font-weight: 600;
  box-shadow: none;
  text-shadow: none;
  -gtk-icon-shadow: none;
}
button.recovery-btn-flat label,
button.recovery-btn-flat image {
  color: rgba(255, 255, 255, 0.86);
}
button.recovery-btn-flat:hover {
  background-image: none;
  background-color: rgba(255, 255, 255, 0.10);
}
button.recovery-btn-flat:active {
  background-image: none;
  background-color: rgba(255, 255, 255, 0.16);
}
button.recovery-btn-primary {
  background-image: none;
  background-color: #3584e4;
  color: #ffffff;
  border: none;
  box-shadow: none;
  text-shadow: none;
  -gtk-icon-shadow: none;
}
button.recovery-btn-primary label,
button.recovery-btn-primary image {
  color: #ffffff;
}
button.recovery-btn-primary:hover {
  background-image: none;
  background-color: #4a93ea;
}
button.recovery-btn-primary:active {
  background-image: none;
  background-color: #2c74cb;
}
expander > title {
  font-weight: 600;
  font-size: 12.5px;
  color: rgba(255, 255, 255, 0.78);
  padding: 4px 2px;
}
)CSS";
  }

  return R"CSS(
window.winome-recovery-window {
  background-color: #fafafa;
  color: #241f31;
  font-size: 13px;
}
window.winome-recovery-window headerbar.recovery-headerbar {
  background-color: #fafafa;
  background-image: none;
  border-bottom: none;
  box-shadow: none;
  min-height: 44px;
  padding: 2px 8px;
}
window.winome-recovery-window headerbar.recovery-headerbar .title {
  font-weight: 700;
  font-size: 13.5px;
  color: #241f31;
}
window.winome-recovery-window headerbar.recovery-headerbar windowcontrols button {
  min-width: 24px;
  min-height: 24px;
  padding: 0;
  border-radius: 999px;
  background-color: rgba(0, 0, 0, 0.06);
  background-image: none;
  border: none;
  box-shadow: none;
  color: #241f31;
}
window.winome-recovery-window headerbar.recovery-headerbar windowcontrols button:hover {
  background-color: rgba(0, 0, 0, 0.12);
}
.recovery-root {
  padding: 4px 24px 22px 24px;
}
.recovery-hero-badge {
  min-width: 44px;
  min-height: 44px;
  border-radius: 999px;
  padding: 10px;
}
.recovery-badge-warn {
  background-color: rgba(229, 134, 0, 0.14);
  color: #ae6200;
}
.recovery-badge-err {
  background-color: rgba(224, 27, 36, 0.12);
  color: #c01c28;
}
.recovery-badge-ok {
  background-color: rgba(38, 162, 105, 0.14);
  color: #1e8449;
}
.recovery-title {
  font-size: 18px;
  font-weight: 700;
  color: #1c1926;
}
.recovery-subtitle {
  font-size: 12.5px;
  color: rgba(0, 0, 0, 0.62);
}
.recovery-section-title {
  font-size: 13px;
  font-weight: 700;
  color: #241f31;
}
.recovery-boxed-list {
  background-color: #ffffff;
  border: 1px solid rgba(0, 0, 0, 0.09);
  border-radius: 12px;
  box-shadow: 0 1px 2px rgba(0, 0, 0, 0.04);
}
.recovery-list-row {
  padding: 10px 14px;
}
.recovery-list-row-sep {
  border-top: 1px solid rgba(0, 0, 0, 0.07);
}
.recovery-list-row-mismatch {
  background-color: rgba(229, 134, 0, 0.06);
}
.recovery-row-icon-ok {
  color: #26a269;
}
.recovery-row-icon-warn {
  color: #c67200;
}
.recovery-row-title {
  font-size: 13px;
  font-weight: 600;
  color: #241f31;
}
.recovery-row-detail {
  font-size: 11.5px;
  color: rgba(0, 0, 0, 0.60);
}
.recovery-pill {
  border-radius: 999px;
  padding: 2px 10px;
  font-size: 11.5px;
  font-weight: 700;
}
.recovery-pill-ok {
  background-color: rgba(38, 162, 105, 0.14);
  color: #1e8449;
}
.recovery-pill-warn {
  background-color: rgba(229, 134, 0, 0.15);
  color: #a65c00;
}
.recovery-log-frame {
  background-color: #f0f0f2;
  border: 1px solid rgba(0, 0, 0, 0.09);
  border-radius: 12px;
}
.recovery-log-view, .recovery-log-view text {
  background-color: #f0f0f2;
  color: #241f31;
  font-family: "Cascadia Mono", "Consolas", monospace;
  font-size: 11.5px;
}
.recovery-banner {
  border-radius: 10px;
  padding: 9px 13px;
  font-size: 12.5px;
  font-weight: 600;
}
.recovery-banner-ok {
  background-color: rgba(38, 162, 105, 0.14);
  color: #1e8449;
}
.recovery-banner-warn {
  background-color: rgba(229, 134, 0, 0.14);
  color: #a65c00;
}
button.recovery-btn {
  background-image: none;
  background-color: rgba(0, 0, 0, 0.07);
  color: #241f31;
  border: none;
  border-radius: 8px;
  padding: 8px 14px;
  min-height: 34px;
  font-weight: 600;
  box-shadow: none;
  text-shadow: none;
  -gtk-icon-shadow: none;
}
button.recovery-btn label,
button.recovery-btn image {
  color: #241f31;
}
button.recovery-btn:hover {
  background-image: none;
  background-color: rgba(0, 0, 0, 0.12);
}
button.recovery-btn:active {
  background-image: none;
  background-color: rgba(0, 0, 0, 0.17);
}
button.recovery-btn-flat {
  background-image: none;
  background-color: transparent;
  color: #241f31;
  border: none;
  border-radius: 8px;
  padding: 4px 10px;
  min-height: 28px;
  font-size: 12px;
  font-weight: 600;
  box-shadow: none;
  text-shadow: none;
  -gtk-icon-shadow: none;
}
button.recovery-btn-flat label,
button.recovery-btn-flat image {
  color: #241f31;
}
button.recovery-btn-flat:hover {
  background-image: none;
  background-color: rgba(0, 0, 0, 0.07);
}
button.recovery-btn-flat:active {
  background-image: none;
  background-color: rgba(0, 0, 0, 0.12);
}
button.recovery-btn-primary {
  background-image: none;
  background-color: #3584e4;
  color: #ffffff;
  border: none;
  box-shadow: none;
  text-shadow: none;
  -gtk-icon-shadow: none;
}
button.recovery-btn-primary label,
button.recovery-btn-primary image {
  color: #ffffff;
}
button.recovery-btn-primary:hover {
  background-image: none;
  background-color: #2c74cb;
}
button.recovery-btn-primary:active {
  background-image: none;
  background-color: #2461ab;
}
expander > title {
  font-weight: 600;
  font-size: 12.5px;
  color: rgba(0, 0, 0, 0.72);
  padding: 4px 2px;
}
)CSS";
}

GtkWidget* make_icon_label_button(const char* icon_name,
                                  const char* label_text,
                                  GtkWidget** out_label = nullptr) {
  GtkWidget* btn = gtk_button_new();
  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
  if (icon_name != nullptr && icon_name[0] != '\0') {
    GtkWidget* img = gtk_image_new_from_icon_name(icon_name);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 15);
    gtk_box_append(GTK_BOX(box), img);
  }
  GtkWidget* lbl = gtk_label_new(label_text ? label_text : "");
  gtk_box_append(GTK_BOX(box), lbl);
  gtk_button_set_child(GTK_BUTTON(btn), box);
  if (out_label != nullptr)
    *out_label = lbl;
  return btn;
}

struct GtkDialogRuntime {
  const CrashRecoveryDialogInput* input = nullptr;
  CrashDialogAction action = CrashDialogAction::ExitKeepTaskbar;
  NativeUiAuditReport audit;
  bool restored = false;
  bool dark = true;
  bool mapped_ok = false;

  GMainLoop* loop = nullptr;
  GtkWidget* window = nullptr;
  GtkWidget* badge_box = nullptr;
  GtkWidget* badge_icon = nullptr;
  GtkWidget* title_lbl = nullptr;
  GtkWidget* subtitle_lbl = nullptr;
  GtkWidget* summary_pill = nullptr;
  GtkWidget* audit_list_box = nullptr;
  GtkWidget* feedback_lbl = nullptr;
  GtkWidget* details_view = nullptr;
  GtkWidget* restore_btn = nullptr;
  GtkWidget* restore_btn_lbl = nullptr;
};

void gtk_recovery_set_banner(GtkDialogRuntime* rt,
                             const std::string& text,
                             bool ok) {
  if (rt == nullptr || rt->feedback_lbl == nullptr)
    return;
  gtk_label_set_text(GTK_LABEL(rt->feedback_lbl), text.c_str());
  gtk_widget_remove_css_class(rt->feedback_lbl, "recovery-banner-ok");
  gtk_widget_remove_css_class(rt->feedback_lbl, "recovery-banner-warn");
  gtk_widget_add_css_class(rt->feedback_lbl,
                           ok ? "recovery-banner-ok" : "recovery-banner-warn");
  gtk_widget_set_visible(rt->feedback_lbl, !text.empty());
}

void gtk_recovery_refresh_ui(GtkDialogRuntime* rt) {
  if (rt == nullptr || rt->input == nullptr)
    return;
  const bool zh = rt->input->zh;
  const bool is_verify = (rt->input->mode == RecoveryDialogMode::PostExitVerify);
  const int mismatches = rt->audit.mismatch_count();
  const bool all_ok = (mismatches == 0);

  if (rt->badge_box != nullptr && rt->badge_icon != nullptr) {
    gtk_widget_remove_css_class(rt->badge_box, "recovery-badge-warn");
    gtk_widget_remove_css_class(rt->badge_box, "recovery-badge-err");
    gtk_widget_remove_css_class(rt->badge_box, "recovery-badge-ok");
    if (all_ok && (is_verify || rt->restored)) {
      gtk_image_set_from_icon_name(GTK_IMAGE(rt->badge_icon),
                                   "emblem-ok-symbolic");
      gtk_widget_add_css_class(rt->badge_box, "recovery-badge-ok");
    } else if (is_verify) {
      gtk_image_set_from_icon_name(GTK_IMAGE(rt->badge_icon),
                                   "dialog-warning-symbolic");
      gtk_widget_add_css_class(rt->badge_box, "recovery-badge-warn");
    } else {
      gtk_image_set_from_icon_name(GTK_IMAGE(rt->badge_icon),
                                   "dialog-error-symbolic");
      gtk_widget_add_css_class(rt->badge_box, "recovery-badge-err");
    }
  }

  if (rt->title_lbl != nullptr) {
    if (is_verify) {
      gtk_label_set_text(
          GTK_LABEL(rt->title_lbl),
          all_ok ? (zh ? "Windows 原生界面已完全还原"
                       : "Windows Native UI Fully Restored")
                 : (zh ? "检测到 Windows 原生界面状态未还原"
                       : "Windows Native UI State Mismatch"));
    } else {
      gtk_label_set_text(
          GTK_LABEL(rt->title_lbl),
          zh ? "WINOME 异常退出恢复" : "WINOME Crash Recovery");
    }
  }

  if (rt->subtitle_lbl != nullptr) {
    if (is_verify) {
      gtk_label_set_text(
          GTK_LABEL(rt->subtitle_lbl),
          all_ok
              ? (zh ? "退出后核验通过：任务栏、工作区与系统浮层均已与原设置一致。"
                    : "Post-exit audit passed: taskbar, workarea, and shell flyouts match expected settings.")
              : (zh ? "退出后核验发现部分原生桌面状态与原设置不一致，可一键恢复。"
                    : "Post-exit verification found native desktop states differing from expected settings."));
    } else {
      gtk_label_set_text(
          GTK_LABEL(rt->subtitle_lbl),
          all_ok
              ? (zh ? "WINOME 意外退出，已自动尝试还原 Windows 原生桌面状态。"
                    : "WINOME exited unexpectedly; native Windows desktop states have been verified.")
              : (zh ? "WINOME 意外退出，且仍有原生桌面状态未还原，请点击下方一键恢复。"
                    : "WINOME exited unexpectedly and native Windows UI mismatches remain."));
    }
  }

  if (rt->summary_pill != nullptr) {
    gtk_widget_remove_css_class(rt->summary_pill, "recovery-pill-ok");
    gtk_widget_remove_css_class(rt->summary_pill, "recovery-pill-warn");
    if (all_ok) {
      gtk_label_set_text(GTK_LABEL(rt->summary_pill),
                         zh ? "全部正常" : "All OK");
      gtk_widget_add_css_class(rt->summary_pill, "recovery-pill-ok");
    } else {
      std::string pill = zh ? (std::to_string(mismatches) + " 项不一致")
                            : (std::to_string(mismatches) + " Mismatch");
      gtk_label_set_text(GTK_LABEL(rt->summary_pill), pill.c_str());
      gtk_widget_add_css_class(rt->summary_pill, "recovery-pill-warn");
    }
  }

  if (rt->audit_list_box != nullptr) {
    while (GtkWidget* ch = gtk_widget_get_first_child(rt->audit_list_box))
      gtk_box_remove(GTK_BOX(rt->audit_list_box), ch);

    for (size_t i = 0; i < rt->audit.items.size(); ++i) {
      const auto& item = rt->audit.items[i];
      GtkWidget* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
      gtk_widget_add_css_class(row, "recovery-list-row");
      if (i > 0)
        gtk_widget_add_css_class(row, "recovery-list-row-sep");
      if (!item.ok)
        gtk_widget_add_css_class(row, "recovery-list-row-mismatch");

      GtkWidget* icon = gtk_image_new_from_icon_name(
          item.ok ? "emblem-ok-symbolic" : "dialog-warning-symbolic");
      gtk_image_set_pixel_size(GTK_IMAGE(icon), 16);
      gtk_widget_add_css_class(
          icon, item.ok ? "recovery-row-icon-ok" : "recovery-row-icon-warn");
      gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
      gtk_box_append(GTK_BOX(row), icon);

      GtkWidget* text_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
      gtk_widget_set_hexpand(text_col, TRUE);

      GtkWidget* t_lbl = gtk_label_new(item.title.c_str());
      gtk_widget_add_css_class(t_lbl, "recovery-row-title");
      gtk_label_set_xalign(GTK_LABEL(t_lbl), 0.0f);
      gtk_box_append(GTK_BOX(text_col), t_lbl);

      std::string detail =
          (zh ? "预期：" : "Expected: ") + item.expected_text +
          (zh ? "  ·  当前：" : "  ·  Actual: ") + item.actual_text;
      GtkWidget* d_lbl = gtk_label_new(detail.c_str());
      gtk_widget_add_css_class(d_lbl, "recovery-row-detail");
      gtk_label_set_xalign(GTK_LABEL(d_lbl), 0.0f);
      gtk_label_set_wrap(GTK_LABEL(d_lbl), TRUE);
      gtk_box_append(GTK_BOX(text_col), d_lbl);

      gtk_box_append(GTK_BOX(row), text_col);

      GtkWidget* state_pill = gtk_label_new(
          item.ok ? (zh ? "正常" : "OK")
                  : (zh ? "需恢复" : "Mismatch"));
      gtk_widget_add_css_class(state_pill, "recovery-pill");
      gtk_widget_add_css_class(
          state_pill, item.ok ? "recovery-pill-ok" : "recovery-pill-warn");
      gtk_widget_set_valign(state_pill, GTK_ALIGN_CENTER);
      gtk_box_append(GTK_BOX(row), state_pill);

      gtk_box_append(GTK_BOX(rt->audit_list_box), row);
    }
  }

  if (rt->details_view != nullptr) {
    GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(rt->details_view));
    const std::string details = build_details_utf8(*rt->input, rt->audit);
    gtk_text_buffer_set_text(buf, details.c_str(), -1);
  }

  if (rt->restore_btn_lbl != nullptr) {
    gtk_label_set_text(
        GTK_LABEL(rt->restore_btn_lbl),
        all_ok
            ? (zh ? "再次执行还原" : "Run Restore Again")
            : (zh ? "一键恢复全部异常项" : "Restore All Now"));
  }
}

void center_gtk_recovery_hwnd(GtkDialogRuntime* rt) {
  if (rt == nullptr || rt->window == nullptr)
    return;
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(rt->window));
  HWND hwnd = surf != nullptr
                  ? static_cast<HWND>(gdk_win32_surface_get_handle(surf))
                  : nullptr;
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  // Disable Win11 DWM outer rounding & border on this GTK4 CSD HWND so DWM
  // never draws a second shadow around GTK4's own CSD drop-shadow margin.
  BOOL dark = rt->dark ? TRUE : FALSE;
  DwmSetWindowAttribute(hwnd, kDwmDarkModeAttr, &dark, sizeof(dark));
  DWORD corner = kDwmCornerDoNotRound;
  DwmSetWindowAttribute(hwnd, kDwmWindowCornerAttr, &corner, sizeof(corner));
  COLORREF no_border = kDwmColorNone;
  DwmSetWindowAttribute(hwnd, kDwmBorderColorAttr, &no_border,
                        sizeof(no_border));

  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  RECT wa{};
  if (mon != nullptr && GetMonitorInfoW(mon, &mi))
    wa = mi.rcWork;
  else
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);

  RECT wr{};
  if (GetWindowRect(hwnd, &wr)) {
    const int win_w = wr.right - wr.left;
    const int win_h = wr.bottom - wr.top;
    if (win_w > 0 && win_h > 0) {
      const int x = wa.left + ((wa.right - wa.left) - win_w) / 2;
      const int y = wa.top + ((wa.bottom - wa.top) - win_h) / 2;
      SetWindowPos(hwnd, HWND_TOPMOST, x, y, 0, 0,
                   SWP_NOSIZE | SWP_SHOWWINDOW);
      SetForegroundWindow(hwnd);
    }
  }
}

bool show_crash_recovery_dialog_gtk(const CrashRecoveryDialogInput& input,
                                    CrashDialogAction* out_action) {
  if (out_action == nullptr)
    return false;
  if (const char* force_win32 = std::getenv("WINOME_FORCE_WIN32_RECOVERY_UI")) {
    if (force_win32[0] == '1')
      return false;
  }

  g_setenv("G_ENABLE_DIAGNOSTIC", "0", FALSE);
  g_setenv("ADW_DISABLE_PORTAL", "1", FALSE);
  g_setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", FALSE);

  if (!gtk_is_initialized() && !gtk_init_check())
    return false;
  GdkDisplay* display = gdk_display_get_default();
  if (display == nullptr)
    return false;

  GtkDialogRuntime rt;
  rt.input = &input;
  rt.audit = input.initial_audit;
  rt.restored = input.state.taskbar_restored;
  rt.dark = system_uses_dark_theme();

  if (GtkSettings* settings = gtk_settings_get_for_display(display)) {
    g_object_set(settings, "gtk-application-prefer-dark-theme",
                 rt.dark ? TRUE : FALSE, nullptr);
  }

  GtkCssProvider* css = gtk_css_provider_new();
  if (css == nullptr)
    return false;
  gtk_css_provider_load_from_string(css, build_gtk_recovery_css(rt.dark));
  gtk_style_context_add_provider_for_display(
      display, GTK_STYLE_PROVIDER(css),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 2);

  GtkWidget* win = gtk_window_new();
  if (win == nullptr) {
    gtk_style_context_remove_provider_for_display(display,
                                                  GTK_STYLE_PROVIDER(css));
    g_object_unref(css);
    return false;
  }
  rt.window = win;

  const bool zh = input.zh;
  const bool is_verify = (input.mode == RecoveryDialogMode::PostExitVerify);
  const char* win_title =
      is_verify
          ? (zh ? "WINOME 原生界面核验" : "WINOME Native UI Audit")
          : (zh ? "WINOME 异常恢复" : "WINOME Crash Recovery");
  gtk_window_set_title(GTK_WINDOW(win), win_title);
  gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
  gtk_window_set_default_size(GTK_WINDOW(win), 640, -1);
  gtk_widget_add_css_class(win, "winome-recovery-window");
  install_bundled_fonts(win);
  enable_gtk_window_touch_compat(win);

  // Authentic GTK4 CSD HeaderBar (single GTK shadow, GNOME close button).
  GtkWidget* headerbar = gtk_header_bar_new();
  gtk_widget_add_css_class(headerbar, "recovery-headerbar");
  gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(headerbar), TRUE);
  gtk_header_bar_set_decoration_layout(GTK_HEADER_BAR(headerbar), ":close");
  GtkWidget* hb_title = gtk_label_new(win_title);
  gtk_widget_add_css_class(hb_title, "title");
  gtk_header_bar_set_title_widget(GTK_HEADER_BAR(headerbar), hb_title);
  gtk_window_set_titlebar(GTK_WINDOW(win), headerbar);

  GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
  gtk_widget_add_css_class(root, "recovery-root");

  // 1. Hero status header (symbolic icon badge + title + subtitle).
  GtkWidget* hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
  rt.badge_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class(rt.badge_box, "recovery-hero-badge");
  gtk_widget_set_valign(rt.badge_box, GTK_ALIGN_CENTER);
  gtk_widget_set_halign(rt.badge_box, GTK_ALIGN_CENTER);
  rt.badge_icon = gtk_image_new_from_icon_name("dialog-warning-symbolic");
  gtk_image_set_pixel_size(GTK_IMAGE(rt.badge_icon), 24);
  gtk_widget_set_hexpand(rt.badge_icon, TRUE);
  gtk_widget_set_vexpand(rt.badge_icon, TRUE);
  gtk_box_append(GTK_BOX(rt.badge_box), rt.badge_icon);
  gtk_box_append(GTK_BOX(hero), rt.badge_box);

  GtkWidget* hero_text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
  gtk_widget_set_hexpand(hero_text, TRUE);
  gtk_widget_set_valign(hero_text, GTK_ALIGN_CENTER);
  rt.title_lbl = gtk_label_new("");
  gtk_widget_add_css_class(rt.title_lbl, "recovery-title");
  gtk_label_set_xalign(GTK_LABEL(rt.title_lbl), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(rt.title_lbl), TRUE);
  gtk_box_append(GTK_BOX(hero_text), rt.title_lbl);

  rt.subtitle_lbl = gtk_label_new("");
  gtk_widget_add_css_class(rt.subtitle_lbl, "recovery-subtitle");
  gtk_label_set_xalign(GTK_LABEL(rt.subtitle_lbl), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(rt.subtitle_lbl), TRUE);
  gtk_box_append(GTK_BOX(hero_text), rt.subtitle_lbl);
  gtk_box_append(GTK_BOX(hero), hero_text);
  gtk_box_append(GTK_BOX(root), hero);

  // 2. Adwaita PreferencesGroup-style section header + single boxed-list card.
  GtkWidget* audit_section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  GtkWidget* audit_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget* audit_title = gtk_label_new(
      zh ? "Windows 原生界面状态核验" : "Windows Native UI Verification");
  gtk_widget_add_css_class(audit_title, "recovery-section-title");
  gtk_label_set_xalign(GTK_LABEL(audit_title), 0.0f);
  gtk_widget_set_hexpand(audit_title, TRUE);
  gtk_box_append(GTK_BOX(audit_hdr), audit_title);

  rt.summary_pill = gtk_label_new("");
  gtk_widget_add_css_class(rt.summary_pill, "recovery-pill");
  gtk_widget_set_valign(rt.summary_pill, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(audit_hdr), rt.summary_pill);

  GtkWidget* recheck_btn = make_icon_label_button(
      "view-refresh-symbolic", zh ? "重新核验" : "Re-check");
  gtk_widget_add_css_class(recheck_btn, "recovery-btn-flat");
  g_signal_connect(
      recheck_btn, "clicked",
      G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        if (r->input->on_recheck_audit != nullptr) {
          r->audit = r->input->on_recheck_audit(r->input->user_data);
          gtk_recovery_refresh_ui(r);
          const bool ok = r->audit.all_ok();
          gtk_recovery_set_banner(
              r,
              ok ? (r->input->zh ? "重新核验完成：所有原生界面状态均已正常。"
                                 : "Re-check complete: all native UI states match.")
                 : (r->input->zh
                        ? ("重新核验完成：仍有 " +
                           std::to_string(r->audit.mismatch_count()) +
                           " 项不一致。")
                        : ("Re-check complete: " +
                           std::to_string(r->audit.mismatch_count()) +
                           " mismatch(es) remain.")),
              ok);
        }
      }),
      &rt);
  gtk_box_append(GTK_BOX(audit_hdr), recheck_btn);
  gtk_box_append(GTK_BOX(audit_section), audit_hdr);

  rt.audit_list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(rt.audit_list_box, "recovery-boxed-list");
  gtk_widget_set_overflow(rt.audit_list_box, GTK_OVERFLOW_HIDDEN);
  gtk_box_append(GTK_BOX(audit_section), rt.audit_list_box);
  gtk_box_append(GTK_BOX(root), audit_section);

  // 3. Feedback banner (hidden until action feedback).
  rt.feedback_lbl = gtk_label_new("");
  gtk_widget_add_css_class(rt.feedback_lbl, "recovery-banner");
  gtk_label_set_xalign(GTK_LABEL(rt.feedback_lbl), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(rt.feedback_lbl), TRUE);
  gtk_widget_set_visible(rt.feedback_lbl, FALSE);
  gtk_box_append(GTK_BOX(root), rt.feedback_lbl);

  // 4. Crash / Shutdown Log Details (expanded in crash mode, collapsible in verify mode).
  GtkWidget* log_scroll = gtk_scrolled_window_new();
  gtk_widget_add_css_class(log_scroll, "recovery-log-frame");
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(log_scroll),
                                 GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_size_request(log_scroll, -1, is_verify ? 130 : 165);
  gtk_widget_set_vexpand(log_scroll, TRUE);

  rt.details_view = gtk_text_view_new();
  gtk_widget_add_css_class(rt.details_view, "recovery-log-view");
  gtk_text_view_set_editable(GTK_TEXT_VIEW(rt.details_view), FALSE);
  gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(rt.details_view), FALSE);
  gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(rt.details_view),
                              GTK_WRAP_WORD_CHAR);
  gtk_text_view_set_left_margin(GTK_TEXT_VIEW(rt.details_view), 12);
  gtk_text_view_set_right_margin(GTK_TEXT_VIEW(rt.details_view), 12);
  gtk_text_view_set_top_margin(GTK_TEXT_VIEW(rt.details_view), 10);
  gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(rt.details_view), 10);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(log_scroll),
                                rt.details_view);

  if (is_verify) {
    GtkWidget* exp = gtk_expander_new(
        zh ? "查看详细核验与退出日志" : "View Detailed Audit & Shutdown Log");
    gtk_expander_set_child(GTK_EXPANDER(exp), log_scroll);
    gtk_expander_set_expanded(GTK_EXPANDER(exp), FALSE);
    gtk_box_append(GTK_BOX(root), exp);
  } else {
    gtk_box_append(GTK_BOX(root), log_scroll);
  }

  // 5. Action Footer (Adwaita button hierarchy).
  GtkWidget* actions_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  GtkWidget* actions_row1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_box_set_homogeneous(GTK_BOX(actions_row1), TRUE);

  rt.restore_btn = make_icon_label_button(
      "edit-undo-symbolic",
      zh ? "一键恢复全部异常项" : "Restore All Now",
      &rt.restore_btn_lbl);
  gtk_widget_add_css_class(rt.restore_btn, "recovery-btn");
  gtk_widget_add_css_class(rt.restore_btn, "recovery-btn-primary");
  g_signal_connect(
      rt.restore_btn, "clicked",
      G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        if (r->input->on_restore_now != nullptr)
          r->restored = r->input->on_restore_now(r->input->user_data);
        if (r->input->on_recheck_audit != nullptr)
          r->audit = r->input->on_recheck_audit(r->input->user_data);
        gtk_recovery_refresh_ui(r);
        const bool ok = r->audit.all_ok();
        gtk_recovery_set_banner(
            r,
            ok ? (r->input->zh
                      ? "已成功恢复所有 Windows 原生界面设置。"
                      : "All Windows native UI settings have been restored.")
               : (r->input->zh
                      ? ("已执行恢复，但仍有 " +
                         std::to_string(r->audit.mismatch_count()) +
                         " 项未完全生效，可稍等片刻后点击「重新核验」或再次恢复。")
                      : ("Restore attempted, but " +
                         std::to_string(r->audit.mismatch_count()) +
                         " item(s) still differ. Wait a moment and re-check or retry.")),
            ok);
      }),
      &rt);
  gtk_box_append(GTK_BOX(actions_row1), rt.restore_btn);

  if (!is_verify) {
    GtkWidget* safe_btn = make_icon_label_button(
        "security-medium-symbolic",
        zh ? "安全模式重启 (禁插件)" : "Restart Safe Mode");
    gtk_widget_add_css_class(safe_btn, "recovery-btn");
    g_signal_connect(
        safe_btn, "clicked",
        G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
          auto* r = static_cast<GtkDialogRuntime*>(ud);
          r->action = CrashDialogAction::RestartSafeMode;
          gtk_window_close(GTK_WINDOW(r->window));
        }),
        &rt);
    gtk_box_append(GTK_BOX(actions_row1), safe_btn);
  }

  GtkWidget* restart_btn = make_icon_label_button(
      "system-reboot-symbolic",
      zh ? "正常重启 WINOME" : "Restart WINOME");
  gtk_widget_add_css_class(restart_btn, "recovery-btn");
  g_signal_connect(
      restart_btn, "clicked",
      G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        r->action = CrashDialogAction::RestartNormal;
        gtk_window_close(GTK_WINDOW(r->window));
      }),
      &rt);
  gtk_box_append(GTK_BOX(actions_row1), restart_btn);
  gtk_box_append(GTK_BOX(actions_wrap), actions_row1);

  GtkWidget* actions_row2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_box_set_homogeneous(GTK_BOX(actions_row2), TRUE);

  GtkWidget* export_btn = make_icon_label_button(
      "document-save-symbolic",
      zh ? "导出排障包 (.zip)" : "Export Diagnostics");
  gtk_widget_add_css_class(export_btn, "recovery-btn");
  g_signal_connect(
      export_btn, "clicked",
      G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        const DiagnosticsExportResult res =
            run_diagnostics_export(*r->input, r->audit, r->restored);
        if (res.ok) {
          gtk_recovery_set_banner(
              r,
              r->input->zh
                  ? ("已导出排障压缩包 (" +
                     std::to_string(res.file_count) +
                     " 个文件)，已在资源管理器中选中。")
                  : ("Exported diagnostics zip (" +
                     std::to_string(res.file_count) +
                     " files) and selected it in Explorer."),
              true);
        } else {
          gtk_recovery_set_banner(
              r,
              r->input->zh
                  ? "导出排障压缩包失败，请直接打开日志目录。"
                  : "Failed to export diagnostics zip; open the log folder instead.",
              false);
        }
      }),
      &rt);
  gtk_box_append(GTK_BOX(actions_row2), export_btn);

  GtkWidget* open_dir_btn = make_icon_label_button(
      "folder-open-symbolic",
      zh ? "打开日志目录" : "Open Logs Folder");
  gtk_widget_add_css_class(open_dir_btn, "recovery-btn");
  g_signal_connect(
      open_dir_btn, "clicked",
      G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        if (!r->input->data_dir.empty()) {
          ShellExecuteW(nullptr, L"open", r->input->data_dir.c_str(),
                        nullptr, nullptr, SW_SHOWNORMAL);
        }
      }),
      &rt);
  gtk_box_append(GTK_BOX(actions_row2), open_dir_btn);

  GtkWidget* close_btn = make_icon_label_button(
      "window-close-symbolic",
      zh ? "关闭" : "Close");
  gtk_widget_add_css_class(close_btn, "recovery-btn");
  g_signal_connect(
      close_btn, "clicked",
      G_CALLBACK(+[](GtkButton* /*b*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        r->action = CrashDialogAction::ExitKeepTaskbar;
        gtk_window_close(GTK_WINDOW(r->window));
      }),
      &rt);
  gtk_box_append(GTK_BOX(actions_row2), close_btn);
  gtk_box_append(GTK_BOX(actions_wrap), actions_row2);
  gtk_box_append(GTK_BOX(root), actions_wrap);

  gtk_window_set_child(GTK_WINDOW(win), root);
  gtk_recovery_refresh_ui(&rt);

  rt.loop = g_main_loop_new(nullptr, FALSE);
  g_signal_connect(
      win, "map",
      G_CALLBACK(+[](GtkWidget* /*w*/, gpointer ud) {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        r->mapped_ok = true;
        center_gtk_recovery_hwnd(r);
      }),
      &rt);
  g_signal_connect(
      win, "close-request",
      G_CALLBACK(+[](GtkWindow* /*w*/, gpointer ud) -> gboolean {
        auto* r = static_cast<GtkDialogRuntime*>(ud);
        if (r->loop != nullptr && g_main_loop_is_running(r->loop))
          g_main_loop_quit(r->loop);
        return FALSE;
      }),
      &rt);

  // Verify surface realization succeeds before entering the main loop; if GTK4
  // cannot create a valid Win32 surface, fall back immediately to Win32 UI.
  gtk_widget_realize(win);
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(win));
  HWND hwnd = surf != nullptr
                  ? static_cast<HWND>(gdk_win32_surface_get_handle(surf))
                  : nullptr;
  if (hwnd == nullptr || !IsWindow(hwnd)) {
    gtk_window_destroy(GTK_WINDOW(win));
    g_main_loop_unref(rt.loop);
    gtk_style_context_remove_provider_for_display(display,
                                                  GTK_STYLE_PROVIDER(css));
    g_object_unref(css);
    return false;
  }

  gtk_window_present(GTK_WINDOW(win));
  g_main_loop_run(rt.loop);

  g_main_loop_unref(rt.loop);
  rt.loop = nullptr;
  if (GTK_IS_WINDOW(win))
    gtk_window_destroy(GTK_WINDOW(win));
  while (g_main_context_pending(nullptr))
    g_main_context_iteration(nullptr, FALSE);
  gtk_style_context_remove_provider_for_display(display,
                                                GTK_STYLE_PROVIDER(css));
  g_object_unref(css);

  *out_action = rt.action;
  return rt.mapped_ok;
}

}  // namespace

// ============================================================================
// Pure Snapshot Serializers / Parsers
// ============================================================================

std::string serialize_recovery_snapshot(const RecoverySnapshot& snap) {
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "{\"version\":2,\"taskbar_state\":%d,"
                "\"work\":[%ld,%ld,%ld,%ld]",
                static_cast<int>(snap.taskbar_state),
                snap.primary_work.left, snap.primary_work.top,
                snap.primary_work.right, snap.primary_work.bottom);
  std::string out = buf;
  if (!snap.extra_works.empty()) {
    out += ",\"extra_works\":[";
    bool first = true;
    for (const RECT& r : snap.extra_works) {
      if (r.right <= r.left || r.bottom <= r.top)
        continue;
      if (!first)
        out += ',';
      first = false;
      char rbuf[128];
      std::snprintf(rbuf, sizeof(rbuf), "[%ld,%ld,%ld,%ld]",
                    r.left, r.top, r.right, r.bottom);
      out += rbuf;
    }
    out += ']';
  }
  if (snap.parked_workspaces)
    out += ",\"parked_ws\":true";
  out += "}\n";
  return out;
}

bool parse_recovery_snapshot(const std::string& raw, RecoverySnapshot* out) {
  if (out == nullptr || raw.empty())
    return false;

  // Backward compatibility with legacy raw binary RECT recovery.dat.
  if (raw.size() == sizeof(RECT) && raw[0] != '{') {
    RECT rc{};
    std::memcpy(&rc, raw.data(), sizeof(rc));
    if (rc.right <= rc.left || rc.bottom <= rc.top)
      return false;
    out->valid = true;
    out->taskbar_state = 2;  // ABS_ALWAYSONTOP
    out->primary_work = rc;
    out->extra_works.clear();
    out->parked_workspaces = false;
    return true;
  }

  RecoverySnapshot parsed;
  size_t pos = 0;
  skip_ws(raw, &pos);
  if (pos >= raw.size() || raw[pos] != '{')
    return false;
  ++pos;
  skip_ws(raw, &pos);
  if (pos < raw.size() && raw[pos] == '}')
    return false;

  bool has_work = false;
  for (;;) {
    std::string key;
    if (!parse_json_str(raw, &pos, &key))
      return false;
    skip_ws(raw, &pos);
    if (pos >= raw.size() || raw[pos] != ':')
      return false;
    ++pos;

    bool ok = true;
    if (key == "taskbar_state") {
      int64_t v = 2;
      ok = parse_json_int64(raw, &pos, &v);
      parsed.taskbar_state = static_cast<int32_t>(v);
    } else if (key == "work") {
      RECT rc{};
      ok = parse_rect_array(raw, &pos, &rc);
      if (ok) {
        parsed.primary_work = rc;
        has_work = (rc.right > rc.left && rc.bottom > rc.top);
      }
    } else if (key == "extra_works") {
      skip_ws(raw, &pos);
      if (pos >= raw.size() || raw[pos] != '[') {
        ok = false;
      } else {
        ++pos;
        skip_ws(raw, &pos);
        if (pos < raw.size() && raw[pos] == ']') {
          ++pos;
        } else {
          for (;;) {
            RECT r{};
            if (!parse_rect_array(raw, &pos, &r)) {
              ok = false;
              break;
            }
            if (r.right > r.left && r.bottom > r.top)
              parsed.extra_works.push_back(r);
            skip_ws(raw, &pos);
            if (pos < raw.size() && raw[pos] == ',') {
              ++pos;
              continue;
            }
            if (pos < raw.size() && raw[pos] == ']') {
              ++pos;
              break;
            }
            ok = false;
            break;
          }
        }
      }
    } else if (key == "parked_ws") {
      ok = parse_json_bool(raw, &pos, &parsed.parked_workspaces);
    } else {
      ok = skip_json_val(raw, &pos);
    }
    if (!ok)
      return false;
    skip_ws(raw, &pos);
    if (pos < raw.size() && raw[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < raw.size() && raw[pos] == '}') {
      ++pos;
      break;
    }
    return false;
  }

  parsed.valid = has_work;
  if (!parsed.valid)
    return false;
  *out = parsed;
  return true;
}

std::string serialize_exit_verify_snapshot(const ExitVerifySnapshot& snap) {
  char buf[320];
  std::snprintf(buf, sizeof(buf),
                "{\"version\":1,\"taskbar_managed\":%s,"
                "\"expected_taskbar_state\":%d,"
                "\"primary\":[%ld,%ld,%ld,%ld]",
                snap.taskbar_managed ? "true" : "false",
                static_cast<int>(snap.expected_taskbar_state),
                snap.primary_monitor.left, snap.primary_monitor.top,
                snap.primary_monitor.right, snap.primary_monitor.bottom);
  std::string out = buf;
  if (!snap.extra_monitors.empty()) {
    out += ",\"extra\":[";
    bool first = true;
    for (const RECT& r : snap.extra_monitors) {
      if (r.right <= r.left || r.bottom <= r.top)
        continue;
      if (!first)
        out += ',';
      first = false;
      char rbuf[128];
      std::snprintf(rbuf, sizeof(rbuf), "[%ld,%ld,%ld,%ld]",
                    r.left, r.top, r.right, r.bottom);
      out += rbuf;
    }
    out += ']';
  }
  if (snap.parked_workspaces)
    out += ",\"parked_ws\":true";
  out += "}\n";
  return out;
}

bool parse_exit_verify_snapshot(const std::string& raw,
                                ExitVerifySnapshot* out) {
  if (out == nullptr || raw.empty())
    return false;
  ExitVerifySnapshot parsed;
  size_t pos = 0;
  skip_ws(raw, &pos);
  if (pos >= raw.size() || raw[pos] != '{')
    return false;
  ++pos;
  skip_ws(raw, &pos);
  if (pos < raw.size() && raw[pos] == '}')
    return false;

  bool has_version = false;
  for (;;) {
    std::string key;
    if (!parse_json_str(raw, &pos, &key))
      return false;
    skip_ws(raw, &pos);
    if (pos >= raw.size() || raw[pos] != ':')
      return false;
    ++pos;

    bool ok = true;
    if (key == "version") {
      int64_t v = 0;
      ok = parse_json_int64(raw, &pos, &v);
      has_version = ok && v >= 1;
    } else if (key == "taskbar_managed") {
      ok = parse_json_bool(raw, &pos, &parsed.taskbar_managed);
    } else if (key == "expected_taskbar_state") {
      int64_t v = 2;
      ok = parse_json_int64(raw, &pos, &v);
      parsed.expected_taskbar_state = static_cast<int32_t>(v);
    } else if (key == "primary") {
      ok = parse_rect_array(raw, &pos, &parsed.primary_monitor);
    } else if (key == "extra") {
      skip_ws(raw, &pos);
      if (pos >= raw.size() || raw[pos] != '[') {
        ok = false;
      } else {
        ++pos;
        skip_ws(raw, &pos);
        if (pos < raw.size() && raw[pos] == ']') {
          ++pos;
        } else {
          for (;;) {
            RECT r{};
            if (!parse_rect_array(raw, &pos, &r)) {
              ok = false;
              break;
            }
            if (r.right > r.left && r.bottom > r.top)
              parsed.extra_monitors.push_back(r);
            skip_ws(raw, &pos);
            if (pos < raw.size() && raw[pos] == ',') {
              ++pos;
              continue;
            }
            if (pos < raw.size() && raw[pos] == ']') {
              ++pos;
              break;
            }
            ok = false;
            break;
          }
        }
      }
    } else if (key == "parked_ws") {
      ok = parse_json_bool(raw, &pos, &parsed.parked_workspaces);
    } else {
      ok = skip_json_val(raw, &pos);
    }
    if (!ok)
      return false;
    skip_ws(raw, &pos);
    if (pos < raw.size() && raw[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < raw.size() && raw[pos] == '}') {
      ++pos;
      break;
    }
    return false;
  }

  parsed.valid = has_version;
  if (!parsed.valid)
    return false;
  *out = std::move(parsed);
  return true;
}

std::string serialize_crash_state(const CrashState& state) {
  std::string out = "{\"reason\":";
  append_json_escaped(state.reason, &out);
  char num[128];
  std::snprintf(num, sizeof(num), ",\"exit_code\":%lu,\"pid\":%lu,",
                static_cast<unsigned long>(state.exit_code),
                static_cast<unsigned long>(state.pid));
  out += num;
  out += "\"timestamp_utc\":";
  append_json_escaped(state.timestamp_utc, &out);
  out += ",\"minidump_path\":";
  append_json_escaped(state.minidump_path, &out);
  out += ",\"log_tail\":";
  append_json_escaped(state.log_tail, &out);
  out += ",\"taskbar_restored\":";
  out += state.taskbar_restored ? "true" : "false";
  out += ",\"safe_mode\":";
  out += state.safe_mode ? "true" : "false";
  out += "}\n";
  return out;
}

bool parse_crash_state(const std::string& json, CrashState* out) {
  if (out == nullptr)
    return false;
  CrashState parsed;
  size_t pos = 0;
  skip_ws(json, &pos);
  if (pos >= json.size() || json[pos] != '{')
    return false;
  ++pos;
  skip_ws(json, &pos);
  if (pos < json.size() && json[pos] == '}') {
    *out = parsed;
    return true;
  }

  for (;;) {
    std::string key;
    if (!parse_json_str(json, &pos, &key))
      return false;
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] != ':')
      return false;
    ++pos;

    bool ok = true;
    if (key == "reason") {
      ok = parse_json_str(json, &pos, &parsed.reason);
    } else if (key == "exit_code") {
      int64_t v = 0;
      ok = parse_json_int64(json, &pos, &v);
      parsed.exit_code = static_cast<uint32_t>(std::max<int64_t>(0, v));
    } else if (key == "pid") {
      int64_t v = 0;
      ok = parse_json_int64(json, &pos, &v);
      parsed.pid = static_cast<uint32_t>(std::max<int64_t>(0, v));
    } else if (key == "timestamp_utc") {
      ok = parse_json_str(json, &pos, &parsed.timestamp_utc);
    } else if (key == "minidump_path") {
      ok = parse_json_str(json, &pos, &parsed.minidump_path);
    } else if (key == "log_tail") {
      ok = parse_json_str(json, &pos, &parsed.log_tail);
    } else if (key == "taskbar_restored") {
      ok = parse_json_bool(json, &pos, &parsed.taskbar_restored);
    } else if (key == "safe_mode") {
      ok = parse_json_bool(json, &pos, &parsed.safe_mode);
    } else {
      ok = skip_json_val(json, &pos);
    }
    if (!ok)
      return false;
    skip_ws(json, &pos);
    if (pos < json.size() && json[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < json.size() && json[pos] == '}') {
      ++pos;
      break;
    }
    return false;
  }

  *out = std::move(parsed);
  return true;
}

// ============================================================================
// Pure Native UI Audit Evaluator + Live Windows Prober
// ============================================================================

NativeUiAuditReport evaluate_native_ui_audit(const NativeUiAuditFacts& facts,
                                             bool zh) {
  NativeUiAuditReport report;
  report.items.reserve(5);

  // 1. Taskbar Auto-Hide setting (Windows Settings -> Taskbar behaviors).
  {
    NativeUiAuditItem item;
    item.id = "taskbar_autohide";
    item.title = zh ? "任务栏「自动隐藏」设置" : "Taskbar Auto-Hide Setting";
    if (!facts.taskbar_managed) {
      item.expected_text = zh ? "保持系统原设置" : "System default (unmanaged)";
      item.actual_text = zh ? "未接管" : "Not modified";
      item.ok = true;
    } else {
      item.expected_text = facts.expected_taskbar_autohide
                               ? (zh ? "开启（自动隐藏）" : "Enabled (Auto-hide)")
                               : (zh ? "关闭（常驻显示）" : "Disabled (Always visible)");
      if (!facts.taskbar_found) {
        item.actual_text = zh ? "未检测到 Explorer 任务栏" : "Explorer taskbar not found";
        item.ok = false;
      } else {
        item.actual_text = facts.actual_taskbar_autohide
                               ? (zh ? "已开启（自动隐藏）" : "Enabled (Auto-hide)")
                               : (zh ? "已关闭（常驻显示）" : "Disabled (Always visible)");
        item.ok = (facts.actual_taskbar_autohide == facts.expected_taskbar_autohide);
      }
    }
    report.items.push_back(std::move(item));
  }

  // 2. Native Taskbar visibility / region / cloak / on-screen position.
  {
    NativeUiAuditItem item;
    item.id = "taskbar_visibility";
    item.title = zh ? "原生任务栏可见性与裁切状态" : "Taskbar Visibility & Region";
    if (!facts.taskbar_managed) {
      item.expected_text = zh ? "保持系统原状态" : "System default (unmanaged)";
      item.actual_text = zh ? "未接管" : "Not modified";
      item.ok = true;
    } else {
      item.expected_text = zh ? "所有屏幕任务栏可见且无裁切/隐藏"
                              : "Visible, unclipped, uncloaked on all monitors";
      if (!facts.taskbar_found) {
        item.actual_text = zh ? "未找到任务栏窗口" : "No taskbar HWND found";
        item.ok = false;
      } else if (facts.hidden_or_clipped_taskbars > 0) {
        item.actual_text =
            zh ? ("仍有 " + std::to_string(facts.hidden_or_clipped_taskbars) +
                  " 个任务栏被隐藏、遮罩或裁切")
               : (std::to_string(facts.hidden_or_clipped_taskbars) +
                  " taskbar(s) hidden, cloaked, or clipped");
        item.ok = false;
      } else if (!facts.expected_taskbar_autohide &&
                 facts.primary_taskbar_offscreen) {
        item.actual_text = zh ? "主屏任务栏仍位于屏幕外"
                              : "Primary taskbar is still off-screen";
        item.ok = false;
      } else {
        item.actual_text = zh ? "全部可见且无异常裁切"
                              : "All taskbars visible & intact";
        item.ok = true;
      }
    }
    report.items.push_back(std::move(item));
  }

  // 3. Desktop workarea top panel strip reservation.
  {
    NativeUiAuditItem item;
    item.id = "desktop_workarea";
    item.title = zh ? "桌面工作区顶部预留空间" : "Desktop Workarea Top Reservation";
    item.expected_text = zh ? "已释放 WINOME 顶栏工作区预留"
                            : "No lingering top panel strip";
    if (facts.lingering_workarea_monitors > 0) {
      item.actual_text =
          zh ? (std::to_string(facts.lingering_workarea_monitors) +
                " 块屏幕顶部仍残留约 " +
                std::to_string(facts.lingering_top_strip_px) + "px 空白条")
             : (std::to_string(facts.lingering_workarea_monitors) +
                " monitor(s) retain a ~" +
                std::to_string(facts.lingering_top_strip_px) + "px top strip");
      item.ok = false;
    } else {
      item.actual_text = zh ? "工作区边界已恢复正常" : "Workarea bounds restored";
      item.ok = true;
    }
    report.items.push_back(std::move(item));
  }

  // 4. Start Menu / Search / Quick Settings flyout availability.
  {
    NativeUiAuditItem item;
    item.id = "shell_flyouts";
    item.title = zh ? "开始菜单 / 搜索 / 系统浮层" : "Start Menu, Search & Shell Flyouts";
    item.expected_text = zh ? "未被隐藏或 DWM 遮罩" : "Not hidden or app-cloaked";
    if (facts.suppressed_flyout_windows > 0) {
      item.actual_text =
          zh ? ("检测到 " + std::to_string(facts.suppressed_flyout_windows) +
                " 个系统浮层窗口仍处于隐藏/抑制状态")
             : (std::to_string(facts.suppressed_flyout_windows) +
                " shell flyout window(s) still suppressed");
      item.ok = false;
    } else {
      item.actual_text = zh ? "状态正常，可正常唤出" : "Available & unsuppressed";
      item.ok = true;
    }
    report.items.push_back(std::move(item));
  }

  // 5. Native Windows notification toasts & hardware OSD.
  {
    NativeUiAuditItem item;
    item.id = "native_notifications";
    item.title = zh ? "原生通知弹窗与硬件音量/亮度条"
                    : "Native Toasts & Hardware OSD";
    item.expected_text = zh ? "未被拦截裁切或 DWM 遮罩"
                            : "Not clipped or app-cloaked";
    if (facts.suppressed_notification_windows > 0) {
      item.actual_text =
          zh ? ("检测到 " +
                std::to_string(facts.suppressed_notification_windows) +
                " 个原生通知/浮窗仍被裁切或遮罩")
             : (std::to_string(facts.suppressed_notification_windows) +
                " native toast/OSD window(s) still clipped/cloaked");
      item.ok = false;
    } else {
      item.actual_text = zh ? "状态正常，无拦截残留" : "Unsuppressed";
      item.ok = true;
    }
    report.items.push_back(std::move(item));
  }

  return report;
}

NativeUiAuditReport probe_windows_native_ui_audit(
    const ExitVerifySnapshot& expected,
    bool zh) {
  NativeUiAuditFacts facts;
  facts.taskbar_managed = expected.valid ? expected.taskbar_managed : true;
  facts.expected_taskbar_autohide =
      expected.valid ? ((expected.expected_taskbar_state & ABS_AUTOHIDE) != 0)
                     : false;

  const DWORD self_pid = GetCurrentProcessId();
  HWND primary_tb = nullptr;
  std::vector<HWND> taskbars;
  auto collect_class = [&](const wchar_t* cls, bool mark_primary) {
    HWND cur = nullptr;
    while ((cur = FindWindowExW(nullptr, cur, cls, nullptr)) != nullptr) {
      DWORD pid = 0;
      GetWindowThreadProcessId(cur, &pid);
      if (pid == 0 || pid == self_pid)
        continue;
      taskbars.push_back(cur);
      if (mark_primary && primary_tb == nullptr)
        primary_tb = cur;
    }
  };
  collect_class(L"Shell_TrayWnd", true);
  collect_class(L"Shell_SecondaryTrayWnd", false);

  facts.taskbar_found = !taskbars.empty();
  bool top_docked = false;
  if (primary_tb != nullptr) {
    APPBARDATA abd{};
    abd.cbSize = sizeof(APPBARDATA);
    abd.hWnd = primary_tb;
    const UINT_PTR st = SHAppBarMessage(ABM_GETSTATE, &abd);
    facts.actual_taskbar_autohide = (st & ABS_AUTOHIDE) != 0;

    APPBARDATA pos_abd{};
    pos_abd.cbSize = sizeof(APPBARDATA);
    pos_abd.hWnd = primary_tb;
    if (SHAppBarMessage(ABM_GETTASKBARPOS, &pos_abd) != 0 &&
        IsWindowVisible(primary_tb)) {
      top_docked = (pos_abd.uEdge == ABE_TOP);
    }
    facts.primary_taskbar_offscreen = !is_hwnd_on_any_monitor(primary_tb);
  } else {
    bool reg_ah = false;
    if (read_stuck_rects3_autohide(&reg_ah))
      facts.actual_taskbar_autohide = reg_ah;
  }

  for (HWND tb : taskbars) {
    if (!IsWindowVisible(tb) || is_hwnd_region_empty(tb) ||
        is_hwnd_cloaked_any(tb)) {
      ++facts.hidden_or_clipped_taskbars;
    }
  }

  struct WorkareaProbeCtx {
    bool top_docked = false;
    int lingering_count = 0;
    int max_strip_px = 0;
  } wa_ctx{top_docked, 0, 0};

  EnumDisplayMonitors(
      nullptr, nullptr,
      +[](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* ctx = reinterpret_cast<WorkareaProbeCtx*>(lp);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (ctx == nullptr || !GetMonitorInfoW(hmon, &mi))
          return TRUE;
        RECT fixed{};
        if (compute_repaired_workarea_after_exit(
                mi.rcMonitor, mi.rcWork, ctx->top_docked, &fixed)) {
          ++ctx->lingering_count;
          const int strip = static_cast<int>(mi.rcWork.top - mi.rcMonitor.top);
          if (strip > ctx->max_strip_px)
            ctx->max_strip_px = strip;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&wa_ctx));
  facts.lingering_workarea_monitors = wa_ctx.lingering_count;
  facts.lingering_top_strip_px = wa_ctx.max_strip_px;

  ShellWindowsProbeCtx sh_ctx{self_pid, 0, 0};
  EnumWindows(probe_shell_windows_proc, reinterpret_cast<LPARAM>(&sh_ctx));
  facts.suppressed_flyout_windows = sh_ctx.suppressed_flyouts;
  facts.suppressed_notification_windows = sh_ctx.suppressed_notifs;

  return evaluate_native_ui_audit(facts, zh);
}

void write_crash_state_emergency_file(const wchar_t* path,
                                      const char* reason,
                                      uint32_t code,
                                      uint32_t pid,
                                      const char* minidump_utf8,
                                      bool safe_mode) {
  if (path == nullptr || path[0] == L'\0')
    return;

  SYSTEMTIME st{};
  GetSystemTime(&st);
  char ts[64];
  std::snprintf(ts, sizeof(ts), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

  char buf[2048];
  size_t idx = 0;
  auto append_lit = [&](const char* lit) {
    while (*lit && idx + 4 < sizeof(buf))
      buf[idx++] = *lit++;
  };

  append_lit("{\"reason\":");
  write_json_escaped_cstr(reason, buf, sizeof(buf), &idx);
  char nums[128];
  std::snprintf(nums, sizeof(nums), ",\"exit_code\":%lu,\"pid\":%lu,",
                static_cast<unsigned long>(code),
                static_cast<unsigned long>(pid));
  append_lit(nums);
  append_lit("\"timestamp_utc\":");
  write_json_escaped_cstr(ts, buf, sizeof(buf), &idx);
  append_lit(",\"minidump_path\":");
  write_json_escaped_cstr(minidump_utf8, buf, sizeof(buf), &idx);
  append_lit(",\"safe_mode\":");
  append_lit(safe_mode ? "true" : "false");
  append_lit("}\n");

  HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(file, buf, static_cast<DWORD>(idx), &written, nullptr);
    CloseHandle(file);
  }
}

std::string read_log_tail_utf8(const std::wstring& log_path, size_t max_bytes) {
  if (log_path.empty() || max_bytes == 0)
    return {};
  HANDLE file = CreateFileW(log_path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return {};

  LARGE_INTEGER sz{};
  std::string out;
  if (GetFileSizeEx(file, &sz) && sz.QuadPart > 0) {
    const LONGLONG want = static_cast<LONGLONG>(max_bytes);
    const LONGLONG start = (sz.QuadPart > want) ? (sz.QuadPart - want) : 0;
    LARGE_INTEGER offset{};
    offset.QuadPart = start;
    if (SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) {
      const DWORD to_read = static_cast<DWORD>(sz.QuadPart - start);
      out.resize(to_read);
      DWORD got = 0;
      if (ReadFile(file, out.data(), to_read, &got, nullptr)) {
        out.resize(got);
        if (start > 0) {
          size_t nl = out.find('\n');
          if (nl != std::string::npos && nl + 1 < out.size())
            out.erase(0, nl + 1);
        }
      } else {
        out.clear();
      }
    }
  }
  CloseHandle(file);
  return out;
}

CrashDialogAction show_crash_recovery_dialog(
    const CrashRecoveryDialogInput& input) {
  CrashDialogAction action = CrashDialogAction::ExitKeepTaskbar;
  if (show_crash_recovery_dialog_gtk(input, &action))
    return action;
  return show_crash_recovery_dialog_win32(input);
}

}  // namespace winome
