// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Host process privileges and DPI awareness.

#include "host-utils.h"

#include <windows.h>
#include <dwmapi.h>
#include <exdisp.h>
#include <objbase.h>
#include <oleauto.h>
#include <propsys.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shldisp.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cctype>
#include <cwchar>
#include <mutex>
#include <thread>

#ifndef DWM_CLOAKED_APP
#define DWM_CLOAKED_APP 0x00000001
#endif
#ifndef DWM_CLOAKED_SHELL
#define DWM_CLOAKED_SHELL 0x00000002
#endif
#ifndef DWM_CLOAKED_INHERITED
#define DWM_CLOAKED_INHERITED 0x00000004
#endif

namespace winome {

namespace {

// SetProcessDpiAwarenessContext lives in user32.dll on Windows 10 1703+; the
// older SetProcessDpiAwareness lives in shcore.dll. Both are loaded
// dynamically so the binary keeps running on older systems.
using SetDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
using SetProcessDpiAwarenessFn = HRESULT(WINAPI*)(PROCESS_DPI_AWARENESS);

std::mutex g_medium_tok_mu;
HANDLE g_cached_medium_primary_token = nullptr;

bool is_token_elevated_handle(HANDLE token) {
  if (token == nullptr)
    return false;
  TOKEN_ELEVATION elev{};
  DWORD ret_len = 0;
  const BOOL ok = GetTokenInformation(token, TokenElevation, &elev,
                                      sizeof(elev), &ret_len);
  return ok != FALSE && elev.TokenIsElevated != 0;
}

// Extract the unelevated Medium-IL linked token directly from our own split-UAC
// admin token (works even when explorer.exe is stopped, restarting, or elevated).
HANDLE duplicate_linked_medium_token_from_self() {
  constexpr DWORD kAccess = TOKEN_QUERY | TOKEN_DUPLICATE |
                            TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                            TOKEN_ADJUST_SESSIONID;
  HANDLE h_self = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &h_self) ||
      h_self == nullptr) {
    return nullptr;
  }
  TOKEN_LINKED_TOKEN linked{};
  DWORD ret_len = 0;
  HANDLE h_primary = nullptr;
  if (GetTokenInformation(h_self, TokenLinkedToken, &linked, sizeof(linked),
                          &ret_len) &&
      linked.LinkedToken != nullptr) {
    if (!is_token_elevated_handle(linked.LinkedToken)) {
      if (!DuplicateTokenEx(linked.LinkedToken, kAccess, nullptr,
                            SecurityImpersonation, TokenPrimary, &h_primary)) {
        h_primary = nullptr;
      }
    }
    CloseHandle(linked.LinkedToken);
  }
  CloseHandle(h_self);
  return h_primary;
}

HANDLE duplicate_medium_primary_token_from_shell_locked() {
  constexpr DWORD kAccess = TOKEN_QUERY | TOKEN_DUPLICATE |
                            TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                            TOKEN_ADJUST_SESSIONID;
  HWND shell_wnd = GetShellWindow();
  if (shell_wnd != nullptr && IsWindow(shell_wnd)) {
    DWORD shell_pid = 0;
    GetWindowThreadProcessId(shell_wnd, &shell_pid);
    if (shell_pid != 0) {
      HANDLE h_shell =
          OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, shell_pid);
      if (h_shell != nullptr) {
        HANDLE h_shell_tok = nullptr;
        HANDLE h_primary = nullptr;
        if (OpenProcessToken(h_shell, TOKEN_DUPLICATE | TOKEN_QUERY,
                             &h_shell_tok) &&
            h_shell_tok != nullptr) {
          // Guard against an elevated explorer.exe returning a High-IL token (#58).
          if (!is_token_elevated_handle(h_shell_tok) &&
              DuplicateTokenEx(h_shell_tok, kAccess, nullptr,
                               SecurityImpersonation, TokenPrimary,
                               &h_primary) &&
              h_primary != nullptr) {
            HANDLE h_cache_copy = nullptr;
            if (DuplicateTokenEx(h_primary, kAccess, nullptr,
                                 SecurityImpersonation, TokenPrimary,
                                 &h_cache_copy) &&
                h_cache_copy != nullptr) {
              if (g_cached_medium_primary_token != nullptr)
                CloseHandle(g_cached_medium_primary_token);
              g_cached_medium_primary_token = h_cache_copy;
            }
          }
          CloseHandle(h_shell_tok);
        }
        CloseHandle(h_shell);
        if (h_primary != nullptr)
          return h_primary;
      }
    }
  }
  // Explorer is stopped/unavailable or elevated: use cached Medium-IL token.
  if (g_cached_medium_primary_token != nullptr) {
    HANDLE h_primary = nullptr;
    if (DuplicateTokenEx(g_cached_medium_primary_token, kAccess, nullptr,
                         SecurityImpersonation, TokenPrimary, &h_primary) &&
        h_primary != nullptr) {
      return h_primary;
    }
  }
  // Final fallback: extract the split-UAC Medium-IL linked token from self.
  HANDLE h_linked = duplicate_linked_medium_token_from_self();
  if (h_linked != nullptr) {
    HANDLE h_cache_copy = nullptr;
    if (DuplicateTokenEx(h_linked, kAccess, nullptr, SecurityImpersonation,
                         TokenPrimary, &h_cache_copy) &&
        h_cache_copy != nullptr) {
      if (g_cached_medium_primary_token != nullptr)
        CloseHandle(g_cached_medium_primary_token);
      g_cached_medium_primary_token = h_cache_copy;
    }
    return h_linked;
  }
  return nullptr;
}

struct ResolvedShortcut {
  std::wstring target_path;
  std::wstring arguments;
  std::wstring working_dir;
  std::wstring aumid;
  int show_cmd = SW_SHOWNORMAL;
};

bool resolve_shell_link_for_launch(const std::wstring& lnk_path,
                                   ResolvedShortcut* out) {
  if (out == nullptr || lnk_path.empty())
    return false;
  *out = ResolvedShortcut{};

  const HRESULT hr_co = CoInitializeEx(
      nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool need_uninit = SUCCEEDED(hr_co);
  if (FAILED(hr_co) && hr_co != RPC_E_CHANGED_MODE)
    return false;

  bool resolved = false;
  IShellLinkW* psl = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_IShellLinkW,
                                 reinterpret_cast<void**>(&psl))) &&
      psl != nullptr) {
    IPersistFile* ppf = nullptr;
    if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile,
                                      reinterpret_cast<void**>(&ppf))) &&
        ppf != nullptr) {
      if (SUCCEEDED(ppf->Load(lnk_path.c_str(), STGM_READ))) {
        wchar_t path_buf[MAX_PATH * 2] = {};
        WIN32_FIND_DATAW wfd{};
        if (SUCCEEDED(psl->GetPath(path_buf, static_cast<int>(
                                                 sizeof(path_buf) /
                                                 sizeof(path_buf[0])),
                                   &wfd, 0)) &&
            path_buf[0] != L'\0') {
          wchar_t expanded[MAX_PATH * 2] = {};
          const DWORD exp_n = ExpandEnvironmentStringsW(
              path_buf, expanded,
              static_cast<DWORD>(sizeof(expanded) / sizeof(expanded[0])));
          out->target_path = (exp_n > 0 && exp_n < sizeof(expanded) / sizeof(expanded[0]))
                                 ? std::wstring(expanded)
                                 : std::wstring(path_buf);
          resolved = true;
        }
        wchar_t args_buf[2048] = {};
        if (SUCCEEDED(psl->GetArguments(args_buf, 2048)) &&
            args_buf[0] != L'\0') {
          out->arguments = args_buf;
        }
        wchar_t dir_buf[MAX_PATH * 2] = {};
        if (SUCCEEDED(psl->GetWorkingDirectory(
                dir_buf, static_cast<int>(sizeof(dir_buf) / sizeof(dir_buf[0])))) &&
            dir_buf[0] != L'\0') {
          out->working_dir = dir_buf;
        }
        int sc = SW_SHOWNORMAL;
        if (SUCCEEDED(psl->GetShowCmd(&sc)) && sc > 0)
          out->show_cmd = sc;

        // Also read PKEY_AppUserModel_ID for packaged/UWP .lnk shortcuts.
        static constexpr PROPERTYKEY kPkeyAppUserModelId = {
            {0x9F4C2855,
             0x9F79,
             0x4B39,
             {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
            5};
        IPropertyStore* pps = nullptr;
        if (SUCCEEDED(psl->QueryInterface(IID_IPropertyStore,
                                          reinterpret_cast<void**>(&pps))) &&
            pps != nullptr) {
          PROPVARIANT pv{};
          PropVariantInit(&pv);
          if (SUCCEEDED(pps->GetValue(kPkeyAppUserModelId, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr &&
                pv.pwszVal[0] != L'\0') {
              out->aumid = pv.pwszVal;
              resolved = true;
            }
            PropVariantClear(&pv);
          }
          pps->Release();
        }
      }
      ppf->Release();
    }
    psl->Release();
  }

  if (need_uninit)
    CoUninitialize();
  return resolved;
}

bool has_extension_ci(const std::wstring& path, const wchar_t* ext) {
  if (ext == nullptr)
    return false;
  const size_t elen = wcslen(ext);
  return path.size() >= elen &&
         _wcsicmp(path.c_str() + path.size() - elen, ext) == 0;
}

std::wstring windows_explorer_exe_path() {
  wchar_t win_dir[MAX_PATH] = {};
  const UINT n = GetWindowsDirectoryW(win_dir, MAX_PATH);
  return (n > 0 && n < MAX_PATH) ? (std::wstring(win_dir, n) + L"\\explorer.exe")
                                 : L"C:\\Windows\\explorer.exe";
}

}  // namespace

bool enable_privilege(const wchar_t* name) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
    return false;
  }

  LUID luid{};
  bool ok = LookupPrivilegeValueW(nullptr, name, &luid);
  if (!ok) {
    CloseHandle(token);
    return false;
  }

  TOKEN_PRIVILEGES tp{};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Luid = luid;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

  // AdjustTokenPrivileges reports success even when the change was a no-op
  // because the caller lacks the privilege; GetLastError() disambiguates.
  ok = AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr) != 0;
  bool granted = ok && GetLastError() == ERROR_SUCCESS;

  CloseHandle(token);
  return granted;
}

bool is_process_elevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    return false;
  TOKEN_ELEVATION elev{};
  DWORD ret_len = 0;
  const BOOL ok = GetTokenInformation(token, TokenElevation, &elev,
                                      sizeof(elev), &ret_len);
  CloseHandle(token);
  return ok != FALSE && elev.TokenIsElevated != 0;
}

bool shell_execute_deelevated(const std::wstring& file,
                              const std::wstring& params,
                              const std::wstring& working_dir,
                              int show_cmd) {
  if (file.empty())
    return false;
  // When explorer.exe is stopped/crashed, skip IShellWindows COM immediately so
  // launching apps never stalls waiting on a dead COM local server (#20).
  if (!is_explorer_shell_running())
    return false;

  const HRESULT hr_co = CoInitializeEx(
      nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool need_uninit = SUCCEEDED(hr_co);
  if (FAILED(hr_co) && hr_co != RPC_E_CHANGED_MODE)
    return false;

  bool launched = false;
  IShellWindows* psw = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr,
                                 CLSCTX_LOCAL_SERVER, IID_IShellWindows,
                                 reinterpret_cast<void**>(&psw))) &&
      psw != nullptr) {
    VARIANT v_loc{};
    VariantInit(&v_loc);
    v_loc.vt = VT_I4;
    v_loc.lVal = CSIDL_DESKTOP;
    VARIANT v_empty{};
    VariantInit(&v_empty);
    long hwnd_desktop = 0;
    IDispatch* pdisp_win = nullptr;
    if (SUCCEEDED(psw->FindWindowSW(&v_loc, &v_empty, SWC_DESKTOP,
                                    &hwnd_desktop, SWFO_NEEDDISPATCH,
                                    &pdisp_win)) &&
        pdisp_win != nullptr) {
      IServiceProvider* psp = nullptr;
      if (SUCCEEDED(pdisp_win->QueryInterface(
              IID_IServiceProvider, reinterpret_cast<void**>(&psp))) &&
          psp != nullptr) {
        IShellBrowser* psb = nullptr;
        if (SUCCEEDED(psp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser,
                                        reinterpret_cast<void**>(&psb))) &&
            psb != nullptr) {
          IShellView* psv = nullptr;
          if (SUCCEEDED(psb->QueryActiveShellView(&psv)) && psv != nullptr) {
            IDispatch* pdisp_view = nullptr;
            if (SUCCEEDED(psv->GetItemObject(
                    SVGIO_BACKGROUND, IID_IDispatch,
                    reinterpret_cast<void**>(&pdisp_view))) &&
                pdisp_view != nullptr) {
              IShellFolderViewDual* psfvd = nullptr;
              if (SUCCEEDED(pdisp_view->QueryInterface(
                      IID_IShellFolderViewDual,
                      reinterpret_cast<void**>(&psfvd))) &&
                  psfvd != nullptr) {
                IDispatch* pdisp_app = nullptr;
                if (SUCCEEDED(psfvd->get_Application(&pdisp_app)) &&
                    pdisp_app != nullptr) {
                  IShellDispatch2* psd = nullptr;
                  if (SUCCEEDED(pdisp_app->QueryInterface(
                          IID_IShellDispatch2,
                          reinterpret_cast<void**>(&psd))) &&
                      psd != nullptr) {
                    BSTR b_file = SysAllocString(file.c_str());
                    VARIANT v_args{};
                    VariantInit(&v_args);
                    if (!params.empty()) {
                      v_args.vt = VT_BSTR;
                      v_args.bstrVal = SysAllocString(params.c_str());
                    }
                    VARIANT v_dir{};
                    VariantInit(&v_dir);
                    if (!working_dir.empty()) {
                      v_dir.vt = VT_BSTR;
                      v_dir.bstrVal = SysAllocString(working_dir.c_str());
                    }
                    VARIANT v_op{};
                    VariantInit(&v_op);
                    v_op.vt = VT_BSTR;
                    v_op.bstrVal = SysAllocString(L"open");
                    VARIANT v_show{};
                    VariantInit(&v_show);
                    v_show.vt = VT_I4;
                    v_show.lVal = show_cmd;

                    AllowSetForegroundWindow(ASFW_ANY);
                    if (b_file != nullptr &&
                        SUCCEEDED(psd->ShellExecute(b_file, v_args, v_dir, v_op,
                                                    v_show))) {
                      launched = true;
                    }
                    if (b_file != nullptr)
                      SysFreeString(b_file);
                    VariantClear(&v_args);
                    VariantClear(&v_dir);
                    VariantClear(&v_op);
                    VariantClear(&v_show);
                    psd->Release();
                  }
                  pdisp_app->Release();
                }
                psfvd->Release();
              }
              pdisp_view->Release();
            }
            psv->Release();
          }
          psb->Release();
        }
        psp->Release();
      }
      pdisp_win->Release();
    }
    psw->Release();
  }

  if (need_uninit)
    CoUninitialize();
  return launched;
}

bool create_process_deelevated(const std::wstring& exe_path,
                               const std::wstring& args,
                               const std::wstring& working_dir,
                               int show_cmd) {
  if (exe_path.empty())
    return false;

  // Enable SeIncreaseQuotaPrivilege on our elevated token so
  // CreateProcessWithTokenW succeeds cleanly.
  (void)enable_privilege(L"SeIncreaseQuotaPrivilege");

  HANDLE h_primary = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_medium_tok_mu);
    h_primary = duplicate_medium_primary_token_from_shell_locked();
  }
  if (h_primary == nullptr)
    return false;

  bool ok = false;
  DWORD last_err = 0;
  std::wstring cmdline = L"\"" + exe_path + L"\"";
  if (!args.empty()) {
    cmdline.push_back(L' ');
    cmdline += args;
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = static_cast<WORD>(show_cmd);
  PROCESS_INFORMATION pi{};
  AllowSetForegroundWindow(ASFW_ANY);
  if (CreateProcessWithTokenW(
          h_primary, 0, exe_path.c_str(), &cmdline[0], 0, nullptr,
          working_dir.empty() ? nullptr : working_dir.c_str(), &si, &pi)) {
    AllowSetForegroundWindow(pi.dwProcessId);
    AllowSetForegroundWindow(ASFW_ANY);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ok = true;
  } else {
    last_err = GetLastError();
    // Fallback when Secondary Logon (seclogon) service is disabled/stopped (#58).
    (void)enable_privilege(L"SeAssignPrimaryTokenPrivilege");
    std::wstring cmdline_as_user = cmdline;
    PROCESS_INFORMATION pi2{};
    if (CreateProcessAsUserW(
            h_primary, exe_path.c_str(), &cmdline_as_user[0], nullptr, nullptr,
            FALSE, 0, nullptr,
            working_dir.empty() ? nullptr : working_dir.c_str(), &si, &pi2)) {
      AllowSetForegroundWindow(pi2.dwProcessId);
      AllowSetForegroundWindow(ASFW_ANY);
      CloseHandle(pi2.hThread);
      CloseHandle(pi2.hProcess);
      ok = true;
      last_err = 0;
    }
  }
  CloseHandle(h_primary);
  if (!ok && last_err != 0)
    SetLastError(last_err);
  return ok;
}

bool cache_medium_il_token_from_explorer() {
  std::lock_guard<std::mutex> lk(g_medium_tok_mu);
  HANDLE tok = duplicate_medium_primary_token_from_shell_locked();
  if (tok != nullptr) {
    CloseHandle(tok);
    return true;
  }
  return g_cached_medium_primary_token != nullptr;
}

bool is_explorer_shell_running() {
  HWND shell_wnd = GetShellWindow();
  return shell_wnd != nullptr && IsWindow(shell_wnd);
}

void restart_explorer_shell_async() {
  std::thread([]() {
    wchar_t win_dir[MAX_PATH] = {};
    const UINT n = GetWindowsDirectoryW(win_dir, MAX_PATH);
    std::wstring explorer_exe =
        (n > 0 && n < MAX_PATH) ? (std::wstring(win_dir, n) + L"\\explorer.exe")
                                : L"C:\\Windows\\explorer.exe";
    if (!create_process_deelevated(explorer_exe, L"", L"", SW_SHOWNORMAL)) {
      SHELLEXECUTEINFOW sei{};
      sei.cbSize = sizeof(sei);
      sei.fMask = SEE_MASK_FLAG_NO_UI;
      sei.lpVerb = L"open";
      sei.lpFile = explorer_exe.c_str();
      sei.nShow = SW_SHOWNORMAL;
      (void)ShellExecuteExW(&sei);
    }
  }).detach();
}

bool launch_deelevated_best_effort(const std::wstring& file,
                                   const std::wstring& params,
                                   const std::wstring& working_dir,
                                   int show_cmd) {
  if (file.empty())
    return false;
  if (shell_execute_deelevated(file, params, working_dir, show_cmd))
    return true;

  const std::wstring explorer_exe = windows_explorer_exe_path();
  if (is_explorer_or_shell_target(file)) {
    const std::wstring exp_args = build_explorer_deelevated_args(file, params);
    return create_process_deelevated(explorer_exe, exp_args, working_dir,
                                     show_cmd);
  }

  // Resolve .lnk shortcuts (most Dash / Start Menu entries) so a transient
  // IShellDispatch2 failure never silently falls through to High-IL
  // ShellExecuteExW (#58).
  if (has_extension_ci(file, L".lnk")) {
    ResolvedShortcut sc;
    if (resolve_shell_link_for_launch(file, &sc)) {
      const std::wstring eff_dir =
          !working_dir.empty() ? working_dir : sc.working_dir;
      const int eff_show = (show_cmd > 0) ? show_cmd : sc.show_cmd;
      if (!sc.target_path.empty() && has_extension_ci(sc.target_path, L".exe")) {
        const DWORD attrs = GetFileAttributesW(sc.target_path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
          std::wstring merged_args = sc.arguments;
          if (!params.empty()) {
            if (!merged_args.empty())
              merged_args.push_back(L' ');
            merged_args += params;
          }
          if (create_process_deelevated(sc.target_path, merged_args, eff_dir,
                                        eff_show)) {
            return true;
          }
        }
      }
      if (!sc.aumid.empty()) {
        const std::wstring apps_arg = L"shell:AppsFolder\\" + sc.aumid;
        if (create_process_deelevated(explorer_exe, apps_arg, eff_dir,
                                      eff_show)) {
          return true;
        }
      }
    }
    // Last Medium-IL fallback for .lnk: ask Medium-IL explorer.exe to open it.
    if (params.empty() &&
        create_process_deelevated(explorer_exe, L"\"" + file + L"\"",
                                  working_dir, show_cmd)) {
      return true;
    }
    return false;
  }

  // For direct .exe paths, fall back to Medium-IL token creation before
  // callers ever consider elevated ShellExecuteExW.
  if (has_extension_ci(file, L".exe")) {
    const DWORD attrs = GetFileAttributesW(file.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      if (create_process_deelevated(file, params, working_dir, show_cmd))
        return true;
    }
    return false;
  }

  // For non-exe documents, folders, .url, or protocol URIs without extra
  // params, delegate to Medium-IL explorer.exe so they open unelevated (#58).
  if (params.empty() &&
      create_process_deelevated(explorer_exe, L"\"" + file + L"\"", working_dir,
                                show_cmd)) {
    return true;
  }
  return false;
}

bool set_process_dpi_aware() {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  auto set_context = reinterpret_cast<SetDpiAwarenessContextFn>(
      reinterpret_cast<void *>(
          user32 != nullptr
              ? GetProcAddress(user32, "SetProcessDpiAwarenessContext")
              : nullptr));
  if (set_context != nullptr)
    return set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE;

  HMODULE shcore = LoadLibraryW(L"shcore.dll");
  auto set_awareness = reinterpret_cast<SetProcessDpiAwarenessFn>(
      reinterpret_cast<void *>(
          shcore != nullptr ? GetProcAddress(shcore, "SetProcessDpiAwareness")
                            : nullptr));
  if (set_awareness == nullptr) {
    if (shcore != nullptr)
      FreeLibrary(shcore);
    return false;
  }

  HRESULT hr = set_awareness(PROCESS_PER_MONITOR_DPI_AWARE);
  FreeLibrary(shcore);
  return SUCCEEDED(hr);
}

std::wstring app_data_dir() {
  wchar_t base[MAX_PATH] = {0};
  DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
  std::wstring dir;
  if (len > 0 && len < MAX_PATH) {
    dir.assign(base, len);
  } else {
    len = GetTempPathW(MAX_PATH, base);
    if (len > 0 && len < MAX_PATH)
      dir.assign(base, len);
  }
  if (!dir.empty() && dir.back() == L'\\')
    dir.pop_back();
  if (!dir.empty())
    dir += L"\\WINOME";
  else
    dir = L"WINOME";
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

std::string app_data_dir_ascii() {
  std::wstring dir = app_data_dir();
  if (dir.empty())
    return {};

  wchar_t short_buf[MAX_PATH] = {0};
  DWORD slen = GetShortPathNameW(dir.c_str(), short_buf, MAX_PATH);
  const std::wstring& chosen =
      (slen > 0 && slen < MAX_PATH) ? std::wstring(short_buf, slen) : dir;

  int bytes = WideCharToMultiByte(CP_UTF8, 0, chosen.c_str(),
                                  static_cast<int>(chosen.size()),
                                  nullptr, 0, nullptr, nullptr);
  if (bytes <= 0)
    return {};
  std::string out(static_cast<size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, chosen.c_str(),
                      static_cast<int>(chosen.size()),
                      out.data(), bytes, nullptr, nullptr);
  return out;
}

bool is_overview_default_blacklisted_window_info(
    const std::string& class_name_utf8,
    const std::string& proc_name_utf8,
    const std::string& title_utf8,
    bool cloaked,
    DWORD cloaked_flags,
    bool has_core_window) {
  auto to_ascii_lower_char = [](unsigned char c) -> char {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a')
                                  : static_cast<char>(c);
  };
  auto ascii_lower = [&](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
      out.push_back(to_ascii_lower_char(c));
    return out;
  };
  auto trim_ws = [](const std::string& s) {
    size_t b = 0;
    while (b < s.size() &&
           (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
      ++b;
    }
    size_t e = s.size();
    while (e > b &&
           (s[e - 1] == ' ' || s[e - 1] == '\t' ||
            s[e - 1] == '\r' || s[e - 1] == '\n')) {
      --e;
    }
    return s.substr(b, e - b);
  };
  auto compact_ascii_lower = [&](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        continue;
      out.push_back(to_ascii_lower_char(c));
    }
    return out;
  };

  const std::string cls_low = ascii_lower(trim_ws(class_name_utf8));
  std::string proc_low = ascii_lower(trim_ws(proc_name_utf8));
  const size_t sep = proc_low.find_last_of("\\/");
  if (sep != std::string::npos)
    proc_low = proc_low.substr(sep + 1);

  const std::string title_trimmed = trim_ws(title_utf8);
  const std::string title_compact = compact_ascii_lower(title_trimmed);

  const DWORD effective_cloak =
      cloaked_flags != 0 ? cloaked_flags : (cloaked ? DWM_CLOAKED_SHELL : 0);
  const bool is_cloaked_any = cloaked || (effective_cloak != 0);

  // 1. "Windows 输入体验" / "Windows Input Experience" (TextInputHost).
  if (proc_low == "textinputhost.exe" ||
      proc_low == "windowsinternal.composableshell.experiences.textinput.inputapp.exe" ||
      title_compact == "windows\xE8\xBE\x93\xE5\x85\xA5\xE4\xBD\x93\xE9\xAA\x8C" ||
      title_compact == "windowsinputexperience") {
    return true;
  }

  // 2. Nameless, blank/ghost windows hosted by explorer.exe (such as hidden
  // ApplicationFrameWindow shells or un-titled WorkerW containers), while
  // keeping normal CabinetWClass / ExploreWClass folder windows and dialogs.
  if (proc_low == "explorer.exe" && title_trimmed.empty()) {
    if (is_cloaked_any)
      return true;
    const bool is_real_explorer_ui =
        cls_low == "cabinetwclass" ||
        cls_low == "explorewclass" ||
        cls_low == "#32770";
    if (!is_real_explorer_ui)
      return true;
  }

  // 3. App-cloaked / inherited-cloaked windows (DWM_CLOAKED_APP = 0x1,
  // DWM_CLOAKED_INHERITED = 0x4) and empty/suspended UWP ApplicationFrameWindow
  // containers that have no live Windows.UI.Core.CoreWindow child (which DWM
  // renders as accent-colored splash screens with a centered icon).
  if ((effective_cloak & (DWM_CLOAKED_APP | DWM_CLOAKED_INHERITED)) != 0)
    return true;

  const bool is_uwp_frame =
      cls_low == "applicationframewindow" ||
      proc_low == "applicationframehost.exe";
  if (is_uwp_frame) {
    if (!has_core_window)
      return true;
    if (title_trimmed.empty() && is_cloaked_any)
      return true;
  }

  // 4. Pre-launched / suspended / cloaked Windows Settings ("设置" / "設定" /
  // "Settings") UWP ghost shells. Windows 10/11 frequently keeps 1-2 cloaked
  // ApplicationFrameWindow shells for SystemSettings in the background that
  // render as solid accent-colored gear splash squares in Overview. An active
  // user-opened Settings window on the current workspace (uncloaked with a
  // live CoreWindow) remains visible.
  const bool is_uwp_settings_host =
      is_uwp_frame ||
      cls_low == "windows.ui.core.corewindow" ||
      proc_low == "systemsettings.exe";
  const bool is_settings_title =
      title_compact == "\xE8\xAE\xBE\xE7\xBD\xAE" ||  // "设置"
      title_compact == "\xE8\xA8\xAD\xE5\xAE\x9A" ||  // "設定"
      title_compact == "settings";
  if (is_uwp_settings_host &&
      (is_settings_title || proc_low == "systemsettings.exe")) {
    if (is_cloaked_any || !has_core_window)
      return true;
  }

  return false;
}

bool is_overview_default_blacklisted_hwnd(HWND hwnd, bool enabled) {
  if (!enabled || hwnd == nullptr)
    return false;

  // Fast path: app-cloaked / inherited-cloaked windows (suspended UWP ghosts)
  // are always blacklisted — check before GetWindowTextW / OpenProcess / UTF-8.
  DWORD cloaked = 0;
  DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
  if ((cloaked & (DWM_CLOAKED_APP | DWM_CLOAKED_INHERITED)) != 0)
    return true;

  auto wide_to_utf8_buf = [](const wchar_t* w) -> std::string {
    if (w == nullptr || w[0] == L'\0')
      return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1)
      return {};
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
    return out;
  };

  wchar_t cls[128] = {};
  GetClassNameW(hwnd, cls, 128);

  bool has_core_window = true;
  if (std::wcscmp(cls, L"ApplicationFrameWindow") == 0) {
    HWND core =
        FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
    if (core == nullptr) {
      // A minimized tombstoned UWP app on the taskbar (cloaked == 0 and
      // IsIconic == TRUE) is still user-opened; a cloaked or non-minimized
      // coreless ApplicationFrameWindow is a suspended splash ghost.
      has_core_window = (cloaked == 0 && IsIconic(hwnd) != FALSE);
    } else {
      DWORD core_cloaked = 0;
      DwmGetWindowAttribute(core, DWMWA_CLOAKED, &core_cloaked,
                            sizeof(core_cloaked));
      if ((core_cloaked & (DWM_CLOAKED_APP | DWM_CLOAKED_INHERITED)) != 0)
        has_core_window = false;
    }
    if (!has_core_window)
      return true;
  }

  wchar_t title[256] = {};
  GetWindowTextW(hwnd, title, 256);

  std::wstring proc_name;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid != 0) {
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != nullptr) {
      wchar_t path[MAX_PATH] = {};
      DWORD len = MAX_PATH;
      if (QueryFullProcessImageNameW(proc, 0, path, &len) && len > 0)
        proc_name.assign(path, len);
      CloseHandle(proc);
    }
  }

  return is_overview_default_blacklisted_window_info(
      wide_to_utf8_buf(cls),
      wide_to_utf8_buf(proc_name.c_str()),
      wide_to_utf8_buf(title),
      cloaked != 0,
      cloaked,
      has_core_window);
}

namespace {

constexpr const wchar_t* kOverlayNoMinOrigProp = L"WINOME_OverlayNoMinOrig";
constexpr const wchar_t* kOverlayBlockCloseProp = L"WINOME_OverlayBlockClose";

LRESULT CALLBACK overlay_nomin_subclass_proc(HWND hwnd,
                                             UINT msg,
                                             WPARAM wParam,
                                             LPARAM lParam) {
  WNDPROC orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kOverlayNoMinOrigProp));
  const bool block_close = GetPropW(hwnd, kOverlayBlockCloseProp) != nullptr;
  if (msg == WM_SYSCOMMAND) {
    if (should_block_overlay_syscommand(wParam, block_close))
      return 0;
  }
  if (msg == WM_CLOSE && block_close) {
    return 0;
  }
  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM>(GWL_STYLE) &&
      lParam != 0) {
    auto* ss = reinterpret_cast<STYLESTRUCT*>(lParam);
    ss->styleNew = strip_overlay_minimize_styles(
        static_cast<LONG_PTR>(ss->styleNew));
  }
  if (msg == WM_SIZE && wParam == SIZE_MINIMIZED && IsWindowVisible(hwnd)) {
    ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
  }
  if (msg == kWmTabletQuerySystemGestureStatus) {
    return static_cast<LRESULT>(kTabletDisableSystemGestures);
  }
  if (msg == WM_NCDESTROY) {
    RemovePropW(hwnd, kOverlayNoMinOrigProp);
    RemovePropW(hwnd, kOverlayBlockCloseProp);
    RemovePropW(hwnd, L"MicrosoftTabletPenServiceProperty");
    if (orig != nullptr) {
      if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR>(overlay_nomin_subclass_proc)) {
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
      }
      return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }
  }
  return orig != nullptr ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

void disable_win32_touch_press_and_hold(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  SetPropW(hwnd, L"MicrosoftTabletPenServiceProperty",
           reinterpret_cast<HANDLE>(kTabletDisableSystemGestures));

  // Block Win32 single-finger Pan & Press-and-Tap WM_GESTURE recognition so
  // DefWindowProcW stops buffering stationary 1-finger WM_POINTERDOWN events
  // until release (while leaving multi-finger WM_POINTER/HID untouched).
  // Note: Win32 SetGestureConfig requires GC_PAN (0x01) in dwWant whenever
  // blocking GC_PAN_WITH_SINGLE_FINGER_* sub-flags; otherwise it fails with
  // ERROR_INVALID_PARAMETER and ignores the whole call!
  struct LocalGestureConfig {
    DWORD dwID;
    DWORD dwWant;
    DWORD dwBlock;
  };
  using SetGestureConfigFn = BOOL(WINAPI*)(HWND, DWORD, UINT,
                                           LocalGestureConfig*, UINT);
  using SetWindowFeedbackSettingFn = BOOL(WINAPI*)(HWND, DWORD, DWORD, UINT32,
                                                   const void*);
  static bool probed = false;
  static SetGestureConfigFn fn = nullptr;
  static SetWindowFeedbackSettingFn feedback_fn = nullptr;
  if (!probed) {
    probed = true;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 != nullptr) {
      fn = reinterpret_cast<SetGestureConfigFn>(
          reinterpret_cast<void*>(GetProcAddress(user32, "SetGestureConfig")));
      feedback_fn = reinterpret_cast<SetWindowFeedbackSettingFn>(
          reinterpret_cast<void*>(
              GetProcAddress(user32, "SetWindowFeedbackSetting")));
    }
  }
  if (fn != nullptr) {
    LocalGestureConfig cfgs[2] = {
        // GID_PAN (4): allow multi-finger pan (GC_PAN=0x01), block 1-finger pan.
        {4u, 0x00000001u, 0x00000002u | 0x00000004u},
        // GID_PRESSANDTAP (7): block all press-and-tap gesture buffering.
        {7u, 0u, 0x00000001u},
    };
    fn(hwnd, 0, 2, cfgs, sizeof(LocalGestureConfig));
  }
  if (feedback_fn != nullptr) {
    BOOL off = FALSE;
    // FEEDBACK_TOUCH_PRESSANDHOLD (9), FEEDBACK_TOUCH_RIGHTTAP (10),
    // FEEDBACK_GESTURE_PRESSANDTAP (11).
    feedback_fn(hwnd, 9u, 0u, sizeof(off), &off);
    feedback_fn(hwnd, 10u, 0u, sizeof(off), &off);
    feedback_fn(hwnd, 11u, 0u, sizeof(off), &off);
  }
}

void harden_shell_overlay_hwnd(HWND hwnd, bool block_close) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  disable_win32_touch_press_and_hold(hwnd);
  const LONG_PTR cur_style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR want_style = strip_overlay_minimize_styles(cur_style);
  if (want_style != cur_style) {
    SetWindowLongPtrW(hwnd, GWL_STYLE, want_style);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_FRAMECHANGED);
  }
  if (block_close) {
    SetPropW(hwnd, kOverlayBlockCloseProp, reinterpret_cast<HANDLE>(1));
    if (HMENU sys_menu = GetSystemMenu(hwnd, FALSE)) {
      EnableMenuItem(sys_menu, SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
    }
  } else {
    RemovePropW(hwnd, kOverlayBlockCloseProp);
  }
  if (GetPropW(hwnd, kOverlayNoMinOrigProp) == nullptr) {
    WNDPROC cur_proc = reinterpret_cast<WNDPROC>(
        GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
    if (cur_proc != nullptr && cur_proc != overlay_nomin_subclass_proc) {
      SetPropW(hwnd, kOverlayNoMinOrigProp,
               reinterpret_cast<HANDLE>(cur_proc));
      SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(overlay_nomin_subclass_proc));
    }
  }
}

namespace {

void sanitize_single_gdk_gl_window(HWND hwnd) {
  if (GetWindowLongPtrW(hwnd, GWLP_HWNDPARENT) != 0)
    SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, 0);

  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  const LONG_PTR want_ex =
      (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) &
      ~static_cast<LONG_PTR>(WS_EX_APPWINDOW);
  if (want_ex != ex)
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, want_ex);

  if ((ex & WS_EX_TOPMOST) != 0) {
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  }

  DWORD cloaked = 0;
  DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
  if (cloaked == 0) {
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  }
}

}  // namespace

void sanitize_gdk_gl_backing_windows() {
  const DWORD self_pid = GetCurrentProcessId();
  HWND hwnd = nullptr;
  while ((hwnd = FindWindowExW(nullptr, hwnd, L"GdkWin32GL", nullptr)) != nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == self_pid)
      sanitize_single_gdk_gl_window(hwnd);
  }
}

bool query_dwm_mpo_disabled() {
  HKEY hkey = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows\\Dwm", 0,
                    KEY_READ | KEY_WOW64_64KEY, &hkey) != ERROR_SUCCESS ||
      hkey == nullptr) {
    return false;
  }
  DWORD type = 0;
  DWORD val = 0;
  DWORD sz = sizeof(val);
  const LSTATUS st = RegQueryValueExW(
      hkey, L"OverlayTestMode", nullptr, &type,
      reinterpret_cast<BYTE*>(&val), &sz);
  RegCloseKey(hkey);
  return is_dwm_mpo_disabled_from_reg_value(st == ERROR_SUCCESS, type, val);
}

bool apply_dwm_mpo_disabled(bool disable_mpo, HWND parent_hwnd) {
  if (query_dwm_mpo_disabled() == disable_mpo)
    return true;

  // Fast path when already elevated: write directly without prompting UAC.
  bool direct_ok = false;
  if (disable_mpo) {
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                        L"SOFTWARE\\Microsoft\\Windows\\Dwm", 0, nullptr, 0,
                        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &hkey,
                        nullptr) == ERROR_SUCCESS &&
        hkey != nullptr) {
      const DWORD val = 5u;
      direct_ok = (RegSetValueExW(hkey, L"OverlayTestMode", 0, REG_DWORD,
                                  reinterpret_cast<const BYTE*>(&val),
                                  sizeof(val)) == ERROR_SUCCESS);
      RegCloseKey(hkey);
    }
  } else {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\Dwm", 0,
                      KEY_SET_VALUE | KEY_WOW64_64KEY, &hkey) == ERROR_SUCCESS &&
        hkey != nullptr) {
      const LSTATUS st = RegDeleteValueW(hkey, L"OverlayTestMode");
      direct_ok = (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND);
      RegCloseKey(hkey);
    }
  }
  if (direct_ok)
    return query_dwm_mpo_disabled() == disable_mpo;

  // Medium-IL path: elevate System32\reg.exe explicitly (never search PATH).
  wchar_t sys_dir[MAX_PATH] = {};
  const UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH)
    return false;
  const std::wstring reg_exe = std::wstring(sys_dir, n) + L"\\reg.exe";
  const std::wstring args = build_dwm_mpo_reg_exe_args(disable_mpo);

  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  sei.hwnd = parent_hwnd;
  sei.lpVerb = L"runas";
  sei.lpFile = reg_exe.c_str();
  sei.lpParameters = args.c_str();
  sei.nShow = SW_HIDE;
  if (!ShellExecuteExW(&sei))
    return false;
  if (sei.hProcess != nullptr) {
    WaitForSingleObject(sei.hProcess, 15000);
    CloseHandle(sei.hProcess);
  }
  return query_dwm_mpo_disabled() == disable_mpo;
}

namespace {

bool is_uwp_or_shell_focus_hwnd(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  wchar_t cls[128] = L"";
  if (GetClassNameW(hwnd, cls, 128) <= 0)
    return false;
  return _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
         _wcsicmp(cls, L"ApplicationFrameWindow") == 0 ||
         _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
         _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
         _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0;
}

}  // namespace

bool acquire_shell_foreground(HWND hwnd, bool current_fg_is_fullscreen) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  if (GetForegroundWindow() == hwnd)
    return true;

  AllowSetForegroundWindow(ASFW_ANY);
  if (SetForegroundWindow(hwnd))
    return GetForegroundWindow() == hwnd;

  // 1) Non-blocking Win32 foreground lock release FIRST: avoid AttachThreadInput
  // against fullscreen DirectX games or busy/hung processes.
  constexpr ULONG_PTR kSyntheticBypassExtra = 0x574E4F31u;
  INPUT unlock_up = {};
  unlock_up.type = INPUT_KEYBOARD;
  unlock_up.ki.wVk = 0xFF;
  unlock_up.ki.dwExtraInfo = kSyntheticBypassExtra;
  unlock_up.ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput(1, &unlock_up, sizeof(INPUT));
  AllowSetForegroundWindow(ASFW_ANY);
  if (SetForegroundWindow(hwnd))
    return GetForegroundWindow() == hwnd;

  INPUT pair[2] = {};
  pair[0].type = INPUT_KEYBOARD;
  pair[0].ki.wVk = 0xFF;
  pair[0].ki.dwExtraInfo = kSyntheticBypassExtra;
  pair[1].type = INPUT_KEYBOARD;
  pair[1].ki.wVk = 0xFF;
  pair[1].ki.dwExtraInfo = kSyntheticBypassExtra;
  pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput(2, pair, sizeof(INPUT));
  AllowSetForegroundWindow(ASFW_ANY);
  BringWindowToTop(hwnd);
  if (SetForegroundWindow(hwnd))
    return GetForegroundWindow() == hwnd;

  // 2) Responsive non-UWP, non-fullscreen Win32 AttachThreadInput fallback.
  HWND fg = GetForegroundWindow();
  if (!current_fg_is_fullscreen && fg != nullptr && IsWindow(fg) &&
      !IsHungAppWindow(fg) && !is_uwp_or_shell_focus_hwnd(fg)) {
    DWORD fg_tid = GetWindowThreadProcessId(fg, nullptr);
    DWORD cur_tid = GetCurrentThreadId();
    if (fg_tid != 0 && fg_tid != cur_tid &&
        AttachThreadInput(cur_tid, fg_tid, TRUE)) {
      BringWindowToTop(hwnd);
      SetForegroundWindow(hwnd);
      SetActiveWindow(hwnd);
      AttachThreadInput(cur_tid, fg_tid, FALSE);
    }
  }

  // 3) UWP/AppContainer CoreWindow fallback (Start/Search/QuickSettings).
  if (GetForegroundWindow() != hwnd) {
    if (!current_fg_is_fullscreen)
      SwitchToThisWindow(hwnd, TRUE);
    if (GetForegroundWindow() != hwnd &&
        is_uwp_or_shell_focus_hwnd(GetForegroundWindow())) {
      INPUT alt_pair[2] = {};
      alt_pair[0].type = INPUT_KEYBOARD;
      alt_pair[0].ki.wVk = VK_MENU;
      alt_pair[0].ki.dwExtraInfo = kSyntheticBypassExtra;
      alt_pair[1].type = INPUT_KEYBOARD;
      alt_pair[1].ki.wVk = VK_MENU;
      alt_pair[1].ki.dwExtraInfo = kSyntheticBypassExtra;
      alt_pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput(2, alt_pair, sizeof(INPUT));
      AllowSetForegroundWindow(ASFW_ANY);
      BringWindowToTop(hwnd);
      SetForegroundWindow(hwnd);
    }
  }
  return GetForegroundWindow() == hwnd;
}

}  // namespace winome
