#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Automated license compatibility guard for settings/ (winome-settings.exe).
# WINOME is GPL-2.0-only; upstream/gnome-control-center contains 114+
# GPL-3.0-or-later and LGPL-3.0-or-later files which are legally incompatible
# with GPL-2.0-only. This guard ensures no GPLv3/LGPLv3/CC-BY-SA source files
# are accidentally copied into settings/ and every source file declares a
# GPL-2.0-compatible SPDX header.

import pathlib
import re
import sys

SOURCE_EXTS = {".c", ".cc", ".cpp", ".h", ".hpp", ".blp", ".ui", ".css", ".in"}
FORBIDDEN_PATTERNS = [
    re.compile(r"GPL-3\.0", re.IGNORECASE),
    re.compile(r"LGPL-3\.0", re.IGNORECASE),
    re.compile(r"version\s+3\s+of\s+the\s+License", re.IGNORECASE),
    re.compile(r"AGPL-", re.IGNORECASE),
    re.compile(r"CC-BY-SA", re.IGNORECASE),
]
ALLOWED_SPDX = {
    "GPL-2.0-only",
    "GPL-2.0-or-later",
    "LGPL-2.1-only",
    "LGPL-2.1-or-later",
    "MIT",
}
SPDX_RE = re.compile(r"SPDX-License-Identifier:\s*([A-Za-z0-9.\-+]+)")


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: check-settings-licenses.py <settings-dir>", file=sys.stderr)
        return 2

    root = pathlib.Path(sys.argv[1])
    if not root.is_dir():
        print(f"ERROR: settings directory not found: {root}", file=sys.stderr)
        return 2

    checked = 0
    errors: list[str] = []

    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix.lower() not in SOURCE_EXTS and path.name != "meson.build":
            continue
        checked += 1
        text = path.read_text(encoding="utf-8", errors="replace")
        rel = path.relative_to(root).as_posix()

        for pat in FORBIDDEN_PATTERNS:
            if pat.search(text):
                errors.append(f"{rel}: contains forbidden GPL-2.0-incompatible license marker ({pat.pattern})")

        head = "\n".join(text.splitlines()[:10])
        m = SPDX_RE.search(head)
        if not m:
            errors.append(f"{rel}: missing SPDX-License-Identifier in top 10 lines")
        elif m.group(1) not in ALLOWED_SPDX:
            errors.append(f"{rel}: disallowed SPDX-License-Identifier '{m.group(1)}' (allowed: {sorted(ALLOWED_SPDX)})")

    if errors:
        for err in errors:
            print(f"[FAIL] {err}", file=sys.stderr)
        return 1

    print(f"[OK] settings license audit passed ({checked} files verified GPL-2.0-only compatible)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
