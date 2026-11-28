#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
"""Inject the resolved WINOME version into a staged GitHub Pages index.html.

The brand tag in docs/index.html (<span id="brandVersionTag">) is a static
fallback for branch-based Pages and for opening the file directly.  When the
site is deployed through GitHub Actions, the workflow copies docs/ to _site/
and calls this script so the tag always reflects the version being published.

Usage:
  inject-site-version.py <index.html> <display-version>

Exit status: 0 on success, 1 when the brand tag is missing, 2 on usage error.
"""

import html
import pathlib
import re
import sys

_BRAND_TAG_RE = re.compile(
    r'(<span\b[^>]*\bid="brandVersionTag"[^>]*>)([^<]*)(</span>)'
)


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2

    path = pathlib.Path(sys.argv[1])
    display = sys.argv[2].strip()
    if not display:
        print("display version must not be empty", file=sys.stderr)
        return 2

    text = path.read_text(encoding="utf-8")
    escaped = html.escape(display, quote=False)
    new_text, replaced = _BRAND_TAG_RE.subn(
        lambda m: m.group(1) + escaped + m.group(3), text, count=1
    )
    if replaced != 1:
        print(f'brandVersionTag span not found in {path}', file=sys.stderr)
        return 1

    path.write_text(new_text, encoding="utf-8")
    print(f"Injected site version: {display}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
