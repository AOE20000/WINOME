#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Resolve the unified WINOME build version and Win32 PE 4-part numeric tuple.
# Priority:
#   1. Explicit --version <val> CLI argument (e.g. Meson -Dwinome_version=...)
#   2. WINOME_VERSION environment variable
#   3. Local/CI build timestamp (YYYYMMDD-HHMMSS) when no version is provided

import argparse
from datetime import datetime
import json
import os
import re
import sys


_TAG_RE = re.compile(r"^[vV](?=\d)")
_TS_RE = re.compile(r"^(\d{4})(\d{2})(\d{2})[-.](\d{2})(\d{2})(\d{2})$")
_LEAD_NUMS_RE = re.compile(r"^(\d+(?:\.\d+){0,3})")


def normalize_version(raw: str, now: datetime | None = None) -> str:
    val = (raw or "").strip()
    if not val:
        dt = now if now is not None else datetime.now()
        return dt.strftime("%Y%m%d-%H%M%S")
    # Strip optional leading 'v' / 'V' from release tags such as 'v0.4.0'
    val = _TAG_RE.sub("", val, count=1)
    # Keep single-line safe characters for C strings / filenames / JSON.
    val = re.sub(r'[\r\n\t"\\]+', "-", val).strip()
    if not val:
        dt = now if now is not None else datetime.now()
        return dt.strftime("%Y%m%d-%H%M%S")
    return val


def resolve_version(explicit: str = "") -> str:
    """Apply the CLI > WINOME_VERSION env > timestamp precedence."""
    val = (explicit or "").strip()
    if not val:
        val = (os.environ.get("WINOME_VERSION") or "").strip()
    return normalize_version(val)


def clamp_u16(n: int) -> int:
    return max(0, min(65535, int(n)))


def version_to_pe_quad(version: str) -> tuple[int, int, int, int]:
    """Convert normalized version string to 4x uint16 Win32 PE FILEVERSION."""
    m_ts = _TS_RE.match(version)
    if m_ts:
        year = clamp_u16(int(m_ts.group(1)))
        mmdd = clamp_u16(int(m_ts.group(2)) * 100 + int(m_ts.group(3)))
        hhmm = clamp_u16(int(m_ts.group(4)) * 100 + int(m_ts.group(5)))
        return (0, year, mmdd, hhmm)

    core = re.split(r"[-+]", version, maxsplit=1)[0]
    m_num = _LEAD_NUMS_RE.match(core)
    if m_num:
        parts = [clamp_u16(int(p)) for p in m_num.group(1).split(".")]
        while len(parts) < 4:
            parts.append(0)
        return (parts[0], parts[1], parts[2], parts[3])

    return (0, 0, 0, 0)


def version_is_prerelease(version: str) -> bool:
    return bool(_TS_RE.match(version)) or ("-" in version)


def run_self_test() -> int:
    fixed = datetime(2026, 11, 29, 4, 5, 12)
    assert normalize_version("", now=fixed) == "20261129-040512"
    assert normalize_version("   ", now=fixed) == "20261129-040512"
    assert normalize_version("v0.4.0", now=fixed) == "0.4.0"
    assert normalize_version("V1.2.3-rc.1", now=fixed) == "1.2.3-rc.1"
    assert normalize_version("0.5.0", now=fixed) == "0.5.0"

    # Regression: CI exports WINOME_VERSION for every build step, so the
    # self-test must stay deterministic even when that variable is present.
    # normalize_version() takes only its arguments; resolve_version() applies
    # the CLI > env > timestamp precedence.
    previous = os.environ.get("WINOME_VERSION")
    os.environ["WINOME_VERSION"] = "v9.9.9"
    try:
        assert normalize_version("", now=fixed) == "20261129-040512"
        assert resolve_version("") == "9.9.9"
        assert resolve_version("v1.2.3") == "1.2.3"
        assert resolve_version("  ") == "9.9.9"
    finally:
        if previous is None:
            os.environ.pop("WINOME_VERSION", None)
        else:
            os.environ["WINOME_VERSION"] = previous

    assert version_to_pe_quad("20261129-040512") == (0, 2026, 1129, 405)
    assert version_to_pe_quad("0.4.0") == (0, 4, 0, 0)
    assert version_to_pe_quad("1.2.3-rc.1") == (1, 2, 3, 0)
    assert version_to_pe_quad("2.3.4.5") == (2, 3, 4, 5)
    assert version_to_pe_quad("99999.1.2") == (65535, 1, 2, 0)
    assert version_to_pe_quad("nightly") == (0, 0, 0, 0)

    assert version_is_prerelease("20261129-040512") is True
    assert version_is_prerelease("0.4.0-rc1") is True
    assert version_is_prerelease("0.4.0") is False
    print("resolve-version self-test passed.")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Resolve WINOME build version")
    ap.add_argument("--version", default="", help="Explicit version or tag")
    ap.add_argument("--json", action="store_true", help="Print JSON payload")
    ap.add_argument("--kv", action="store_true", help="Print KEY=VALUE lines")
    ap.add_argument("--meson-lines", action="store_true",
                    help="Print 4 fixed lines (version, quad, quad_dot, fileflags) for Meson")
    ap.add_argument("--self-test", action="store_true", help="Run internal unit checks")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    ver = resolve_version(args.version)
    quad = version_to_pe_quad(ver)
    quad_comma = f"{quad[0]},{quad[1]},{quad[2]},{quad[3]}"
    quad_dot = f"{quad[0]}.{quad[1]}.{quad[2]}.{quad[3]}"
    fileflags = "0x2L" if version_is_prerelease(ver) else "0x0L"

    if args.json:
        print(json.dumps({
            "version": ver,
            "quad": quad_comma,
            "quad_dot": quad_dot,
            "fileflags": fileflags,
        }))
    elif args.kv:
        print(f"version={ver}")
        print(f"quad={quad_comma}")
        print(f"quad_dot={quad_dot}")
        print(f"fileflags={fileflags}")
    elif args.meson_lines:
        print(ver)
        print(quad_comma)
        print(quad_dot)
        print(fileflags)
    else:
        print(ver)
    return 0


if __name__ == "__main__":
    sys.exit(main())
