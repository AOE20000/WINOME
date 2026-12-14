#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Local build hot-swap helper for build.sh:
# When winome.exe is currently running AND its version is a timestamp build
# (YYYYMMDD-HHMMSS), gracefully shuts it down over \\.\pipe\WINOME_Shell_IPC,
# waits for winome.exe / watchdog / sibling workers to release file locks,
# replaces the executables in the running directory, and relaunches winome.exe.
# Never touches formal tagged releases (e.g. 0.4.0, 1.0.0-rc1).

import argparse
import ctypes
from ctypes import wintypes
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time

_TS_VERSION_RE = re.compile(r"^\d{8}[-.]\d{6}$")
_SHELL_PIPE = r"\\.\pipe\WINOME_Shell_IPC"

PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
TH32CS_SNAPPROCESS = 0x00000002
INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value
GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
SW_SHOWNORMAL = 1


def is_timestamp_version(version: str) -> bool:
    return bool(_TS_VERSION_RE.fullmatch((version or "").strip()))


def normalize_win_path(p: str) -> str:
    if not p:
        return ""
    return os.path.normcase(os.path.normpath(os.path.abspath(p)))


def same_directory(dir_a: str, dir_b: str) -> bool:
    if not dir_a or not dir_b:
        return False
    return normalize_win_path(dir_a) == normalize_win_path(dir_b)


def is_path_under(path: str, parent_dir: str) -> bool:
    if not path or not parent_dir:
        return False
    p = normalize_win_path(path)
    d = normalize_win_path(parent_dir)
    return p == d or p.startswith(d + os.sep)


def should_auto_hotswap(running: bool, version: str, no_restart: bool, is_ci: bool) -> bool:
    if no_restart or is_ci or not running:
        return False
    return is_timestamp_version(version)


def query_shell_ipc(req_obj: dict, timeout_ms: int = 1200) -> dict | None:
    if os.name != "nt":
        return None
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.WaitNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD]
    k32.WaitNamedPipeW.restype = wintypes.BOOL
    k32.WriteFile.argtypes = [
        wintypes.HANDLE, wintypes.LPCVOID, wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
    ]
    k32.WriteFile.restype = wintypes.BOOL
    k32.ReadFile.argtypes = [
        wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
    ]
    k32.ReadFile.restype = wintypes.BOOL
    k32.PeekNamedPipe.argtypes = [
        wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD, wintypes.LPVOID,
        ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
    ]
    k32.PeekNamedPipe.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL

    pipe_name = os.environ.get("WINOME_IPC_PIPE_NAME") or _SHELL_PIPE
    deadline = time.monotonic() + max(0.1, timeout_ms / 1000.0)
    handle = INVALID_HANDLE_VALUE
    while True:
        handle = k32.CreateFileW(
            pipe_name, GENERIC_READ | GENERIC_WRITE, 0, None, OPEN_EXISTING, 0, None
        )
        if handle != INVALID_HANDLE_VALUE:
            break
        err = ctypes.get_last_error()
        if err != 231:  # ERROR_PIPE_BUSY
            return None
        rem_ms = int((deadline - time.monotonic()) * 1000)
        if rem_ms <= 0:
            return None
        k32.WaitNamedPipeW(pipe_name, min(rem_ms, 100))

    try:
        payload = (json.dumps(req_obj, separators=(",", ":")) + "\n").encode("utf-8")
        written = wintypes.DWORD(0)
        if not k32.WriteFile(handle, payload, len(payload), ctypes.byref(written), None):
            return None
        buf = bytearray()
        reply_deadline = time.monotonic() + max(1.5, timeout_ms / 1000.0 * 2)
        chunk = ctypes.create_string_buffer(4096)
        while len(buf) < 2 * 1024 * 1024:
            avail = wintypes.DWORD(0)
            if not k32.PeekNamedPipe(handle, None, 0, None, ctypes.byref(avail), None):
                break
            if avail.value == 0:
                if time.monotonic() >= reply_deadline:
                    break
                time.sleep(0.01)
                continue
            to_read = min(len(chunk), avail.value)
            got = wintypes.DWORD(0)
            if not k32.ReadFile(handle, chunk, to_read, ctypes.byref(got), None) or got.value == 0:
                break
            data = chunk.raw[: got.value]
            nl = data.find(b"\n")
            if nl >= 0:
                buf.extend(data[:nl])
                break
            buf.extend(data)
        if not buf:
            return None
        return json.loads(buf.decode("utf-8", errors="replace").strip())
    except Exception:
        return None
    finally:
        k32.CloseHandle(handle)


def get_process_image_path(pid: int) -> str:
    if os.name != "nt" or pid <= 0:
        return ""
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.QueryFullProcessImageNameW.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)
    ]
    k32.QueryFullProcessImageNameW.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL

    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(1024)
        sz = wintypes.DWORD(1024)
        if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(sz)):
            return buf.value
        return ""
    finally:
        k32.CloseHandle(h)


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wintypes.DWORD),
        ("cntUsage", wintypes.DWORD),
        ("th32ProcessID", wintypes.DWORD),
        ("th32DefaultHeapID", ctypes.c_void_p),
        ("th32ModuleID", wintypes.DWORD),
        ("cntThreads", wintypes.DWORD),
        ("th32ParentProcessID", wintypes.DWORD),
        ("pcPriClassBase", wintypes.LONG),
        ("dwFlags", wintypes.DWORD),
        ("szExeFile", wintypes.WCHAR * 260),
    ]


def enum_processes_by_name(names_lower: set[str]) -> list[tuple[int, str, str]]:
    if os.name != "nt":
        return []
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    k32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    k32.Process32FirstW.restype = wintypes.BOOL
    k32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    k32.Process32NextW.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL

    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snap == INVALID_HANDLE_VALUE:
        return []
    out: list[tuple[int, str, str]] = []
    try:
        pe = PROCESSENTRY32W()
        pe.dwSize = ctypes.sizeof(PROCESSENTRY32W)
        ok = k32.Process32FirstW(snap, ctypes.byref(pe))
        while ok:
            exe_name = pe.szExeFile.lower()
            if exe_name in names_lower:
                pid = int(pe.th32ProcessID)
                out.append((pid, exe_name, get_process_image_path(pid)))
            ok = k32.Process32NextW(snap, ctypes.byref(pe))
    finally:
        k32.CloseHandle(snap)
    return out


def is_pid_alive(pid: int) -> bool:
    if os.name != "nt" or pid <= 0:
        return False
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    k32.GetExitCodeProcess.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL

    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return False
    try:
        code = wintypes.DWORD(0)
        if not k32.GetExitCodeProcess(h, ctypes.byref(code)):
            return False
        return code.value == 259  # STILL_ACTIVE
    finally:
        k32.CloseHandle(h)


def read_pe_file_version(exe_path: str) -> str:
    if os.name != "nt" or not exe_path or not os.path.isfile(exe_path):
        return ""
    ver = ctypes.WinDLL("version", use_last_error=True)
    ver.GetFileVersionInfoSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
    ver.GetFileVersionInfoSizeW.restype = wintypes.DWORD
    ver.GetFileVersionInfoW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID]
    ver.GetFileVersionInfoW.restype = wintypes.BOOL
    ver.VerQueryValueW.argtypes = [
        wintypes.LPCVOID, wintypes.LPCWSTR, ctypes.POINTER(wintypes.LPVOID),
        ctypes.POINTER(wintypes.UINT),
    ]
    ver.VerQueryValueW.restype = wintypes.BOOL

    dummy = wintypes.DWORD(0)
    size = ver.GetFileVersionInfoSizeW(exe_path, ctypes.byref(dummy))
    if size <= 0:
        return ""
    buf = ctypes.create_string_buffer(size)
    if not ver.GetFileVersionInfoW(exe_path, 0, size, buf):
        return ""
    val_ptr = wintypes.LPVOID()
    val_len = wintypes.UINT(0)
    for subblock in (
        r"\StringFileInfo\040904B0\FileVersion",
        r"\StringFileInfo\040904E4\FileVersion",
    ):
        if ver.VerQueryValueW(buf, subblock, ctypes.byref(val_ptr), ctypes.byref(val_len)):
            if val_ptr.value and val_len.value > 0:
                return ctypes.wstring_at(val_ptr.value).strip()
    return ""


def inspect_running_winome(build_dir: str = "") -> dict:
    info = {
        "running": False,
        "pid": 0,
        "watchdog_pid": 0,
        "version": "",
        "is_timestamp": False,
        "exe_path": "",
        "in_build_dir": False,
        "source": "none",
    }

    # 1. Preferred: live IPC status query (works across Medium->High IL boundary).
    resp = query_shell_ipc({"cmd": "status"}, timeout_ms=800)
    if isinstance(resp, dict) and resp.get("ok") is True:
        res = resp.get("result") or {}
        pid = int(res.get("pid") or 0)
        wd_pid = int(res.get("watchdog_pid") or 0)
        version = str(res.get("version") or "").strip()
        exe_path = get_process_image_path(pid)
        if pid > 0 and is_pid_alive(pid):
            info["running"] = True
            info["pid"] = pid
            info["watchdog_pid"] = wd_pid
            info["version"] = version or read_pe_file_version(exe_path)
            info["exe_path"] = exe_path
            info["source"] = "ipc"

    # 2. Fallback: process snapshot + PE VERSIONINFO (e.g. if IPC is busy/starting).
    if not info["running"]:
        procs = enum_processes_by_name({"winome.exe"})
        if procs:
            # Prefer a process that has a resolvable path and is not a --watchdog child.
            chosen = None
            for pid, _name, path in procs:
                if path:
                    chosen = (pid, path)
                    break
            if chosen is None:
                chosen = (procs[0][0], procs[0][2])
            info["running"] = True
            info["pid"] = chosen[0]
            info["exe_path"] = chosen[1]
            info["version"] = read_pe_file_version(chosen[1])
            info["source"] = "process"

    info["is_timestamp"] = is_timestamp_version(info["version"])
    if info["exe_path"] and build_dir:
        info["in_build_dir"] = is_path_under(info["exe_path"], build_dir)
    return info


def stop_running_winome(pid: int, watchdog_pid: int, exe_path: str, timeout_sec: float) -> int:
    # 1. Request clean shutdown over WINOME_Shell_IPC first.
    ipc_ok = False
    resp = query_shell_ipc({"cmd": "quit"}, timeout_ms=1500)
    if isinstance(resp, dict) and resp.get("ok") is True:
        ipc_ok = True

    # 2. Fallback: invoke `winome.exe --quit` if IPC did not acknowledge.
    if not ipc_ok and exe_path and os.path.isfile(exe_path):
        try:
            subprocess.run([exe_path, "--quit"], timeout=4, check=False,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception:
            pass

    target_dir = os.path.dirname(exe_path) if exe_path else ""
    deadline = time.monotonic() + max(1.0, timeout_sec)

    while time.monotonic() < deadline:
        still_alive = False
        if pid > 0 and is_pid_alive(pid):
            still_alive = True
        if watchdog_pid > 0 and is_pid_alive(watchdog_pid):
            still_alive = True
        if not still_alive and target_dir:
            for proc_pid, _name, proc_path in enum_processes_by_name(
                {"winome.exe", "winome-worker.exe", "winome-settings.exe"}
            ):
                if proc_path and same_directory(os.path.dirname(proc_path), target_dir):
                    still_alive = True
                    break
        if not still_alive:
            # Brief settle delay for Windows file lock release.
            time.sleep(0.25)
            return 0
        time.sleep(0.15)

    return 1


def plan_replace_copies(build_dir: str, target_dir: str, bundle_dir: str = "") -> list[tuple[str, str]]:
    """Compute (src, dst) pairs to copy freshly built WINOME binaries into target_dir."""
    pairs: list[tuple[str, str]] = []
    bin_dir = os.path.join(build_dir, "bin")
    candidates = [
        (os.path.join(bin_dir, "winome.exe"), "winome.exe"),
        (os.path.join(bin_dir, "winome-worker.exe"), "winome-worker.exe"),
        (os.path.join(bin_dir, "winome-ctl.exe"), "winome-ctl.exe"),
        (os.path.join(bin_dir, "winome-settings.exe"), "winome-settings.exe"),
    ]
    for src, fname in candidates:
        if not os.path.isfile(src):
            continue
        dst = os.path.join(target_dir, fname)
        if normalize_win_path(src) == normalize_win_path(dst):
            continue
        # Always replace winome.exe & winome-worker.exe; copy sibling ctl/settings
        # when target is a portable bundle or already contains them.
        if fname in ("winome.exe", "winome-worker.exe") or os.path.isfile(dst) or os.path.isfile(
            os.path.join(target_dir, "libgtk-4-1.dll")
        ):
            pairs.append((src, dst))

    # Sync newly required runtime DLLs (e.g. libadwaita-1-0.dll) if target_dir
    # carries runtime DLLs next to winome.exe.
    if os.path.isfile(os.path.join(target_dir, "libgtk-4-1.dll")):
        dll_sources = []
        if bundle_dir and os.path.isdir(bundle_dir):
            dll_sources.append(bundle_dir)
        if os.path.isdir(bin_dir):
            dll_sources.append(bin_dir)
        seen_dst = {normalize_win_path(d) for _, d in pairs}
        for ddir in dll_sources:
            for entry in os.listdir(ddir):
                if not entry.lower().endswith(".dll"):
                    continue
                src = os.path.join(ddir, entry)
                dst = os.path.join(target_dir, entry)
                key = normalize_win_path(dst)
                if key in seen_dst or normalize_win_path(src) == key:
                    continue
                if not os.path.isfile(dst) or os.path.getmtime(src) > os.path.getmtime(dst):
                    pairs.append((src, dst))
                    seen_dst.add(key)
    return pairs


def replace_binaries(build_dir: str, target_exe: str, bundle_dir: str = "") -> int:
    target_dir = os.path.dirname(target_exe)
    if not target_dir or not os.path.isdir(target_dir):
        print(f"ERROR: target directory does not exist: {target_dir}", file=sys.stderr)
        return 1
    copies = plan_replace_copies(build_dir, target_dir, bundle_dir)
    for src, dst in copies:
        # Retry briefly in case antivirus or Windows holds a transient lock.
        last_err = None
        for _ in range(10):
            try:
                shutil.copy2(src, dst)
                last_err = None
                break
            except OSError as exc:
                last_err = exc
                time.sleep(0.2)
        if last_err is not None:
            print(f"ERROR: failed to copy {src} -> {dst}: {last_err}", file=sys.stderr)
            return 1
    print(f"Replaced {len(copies)} file(s) in {target_dir}")
    return 0


def launch_detached(exe_path: str) -> int:
    if not exe_path or not os.path.isfile(exe_path):
        print(f"ERROR: executable not found: {exe_path}", file=sys.stderr)
        return 1
    workdir = os.path.dirname(exe_path)
    if os.name == "nt":
        # Prefer CREATE_BREAKAWAY_FROM_JOB so closing a parent terminal / IDE
        # task Job Object never kills the newly relaunched WINOME desktop.
        DETACHED_PROCESS = 0x00000008
        CREATE_NEW_PROCESS_GROUP = 0x00000200
        CREATE_BREAKAWAY_FROM_JOB = 0x01000000
        flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB
        try:
            subprocess.Popen(
                [exe_path],
                cwd=workdir,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                creationflags=flags,
                close_fds=True,
            )
            return 0
        except OSError:
            pass

        # Fallback when parent Job Object forbids breakaway (e.g. IDE task
        # runners): delegate launch to desktop explorer.exe so the restarted
        # WINOME process lives outside the caller's Job Object, and wait for the
        # stub explorer.exe handoff + new winome.exe process to actually appear
        # before returning (otherwise an immediate parent Job teardown kills the
        # stub before Explorer completes the handoff).
        try:
            proc = subprocess.Popen(
                ["explorer.exe", exe_path],
                cwd=workdir,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                close_fds=True,
            )
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                pass
            deadline = time.monotonic() + 4.0
            while time.monotonic() < deadline:
                if enum_processes_by_name({"winome.exe"}):
                    return 0
                time.sleep(0.15)
            # Fall through to ShellExecuteW if Explorer handoff didn't spawn it.
        except OSError:
            pass

        shell32 = ctypes.WinDLL("shell32", use_last_error=True)
        shell32.ShellExecuteW.argtypes = [
            wintypes.HWND, wintypes.LPCWSTR, wintypes.LPCWSTR,
            wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.c_int,
        ]
        shell32.ShellExecuteW.restype = wintypes.HINSTANCE
        rc = shell32.ShellExecuteW(None, "open", exe_path, None, workdir, SW_SHOWNORMAL)
        if rc <= 32:
            print(f"ERROR: ShellExecuteW failed (rc={rc}) for {exe_path}", file=sys.stderr)
            return 1
        return 0
    subprocess.Popen([exe_path], cwd=workdir, start_new_session=True)
    return 0


def run_self_test() -> int:
    assert is_timestamp_version("20261213-221254") is True
    assert is_timestamp_version("20261207.123128") is True
    assert is_timestamp_version("0.4.0") is False
    assert is_timestamp_version("1.0.0-rc1") is False
    assert is_timestamp_version("v0.4.0") is False
    assert is_timestamp_version("") is False

    assert should_auto_hotswap(True, "20261213-221254", False, False) is True
    assert should_auto_hotswap(True, "0.4.0", False, False) is False
    assert should_auto_hotswap(False, "20261213-221254", False, False) is False
    assert should_auto_hotswap(True, "20261213-221254", True, False) is False
    assert should_auto_hotswap(True, "20261213-221254", False, True) is False

    assert same_directory(r"E:\GTK of Windows GNOME\build\bin",
                          r"e:\gtk of windows gnome\build\bin\\") is True
    assert is_path_under(r"E:\GTK of Windows GNOME\build\bin\winome.exe",
                         r"E:\GTK of Windows GNOME\build") is True
    assert is_path_under(r"E:\GJ\WINOME-portable\winome.exe",
                         r"E:\GTK of Windows GNOME\build") is False
    print("dev-hotswap self-test passed.")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="WINOME local build hot-swap helper")
    sub = ap.add_subparsers(dest="cmd")

    p_ins = sub.add_parser("inspect", help="Inspect running winome.exe")
    p_ins.add_argument("--build-dir", default="")
    p_ins.add_argument("--json", action="store_true")

    p_stop = sub.add_parser("stop", help="Gracefully stop running winome.exe")
    p_stop.add_argument("--pid", type=int, default=0)
    p_stop.add_argument("--watchdog-pid", type=int, default=0)
    p_stop.add_argument("--exe", default="")
    p_stop.add_argument("--timeout", type=float, default=10.0)

    p_rep = sub.add_parser("replace", help="Replace binaries in target running directory")
    p_rep.add_argument("--build-dir", required=True)
    p_rep.add_argument("--target-exe", required=True)
    p_rep.add_argument("--bundle-dir", default="")

    p_run = sub.add_parser("launch", help="Launch winome.exe detached")
    p_run.add_argument("--exe", required=True)

    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.cmd == "inspect":
        info = inspect_running_winome(args.build_dir)
        if args.json:
            print(json.dumps(info))
        else:
            print(f"RUNNING={1 if info['running'] else 0}")
            print(f"PID={info['pid']}")
            print(f"WATCHDOG_PID={info['watchdog_pid']}")
            print(f"VERSION={info['version']}")
            print(f"IS_TIMESTAMP={1 if info['is_timestamp'] else 0}")
            print(f"EXE_PATH={info['exe_path']}")
            print(f"IN_BUILD_DIR={1 if info['in_build_dir'] else 0}")
        return 0
    if args.cmd == "stop":
        return stop_running_winome(args.pid, args.watchdog_pid, args.exe, args.timeout)
    if args.cmd == "replace":
        return replace_binaries(args.build_dir, args.target_exe, args.bundle_dir)
    if args.cmd == "launch":
        return launch_detached(args.exe)

    ap.print_help()
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
