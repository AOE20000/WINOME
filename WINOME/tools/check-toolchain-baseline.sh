#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Compare the live MSYS2 UCRT64 environment against toolchain-baseline.txt.
#
# The automated build and the local build once disagreed because CI linked
# against a newer GTK than the developer machine (see the header of
# toolchain-baseline.txt). `msys2/setup-msys2` with `update: false` inherits
# whatever the runner image cached, so the version drifts silently. This script
# turns that silent drift into a hard failure.
#
# Usage:
#   WINOME/tools/check-toolchain-baseline.sh            # verify, exit 1 on drift
#   WINOME/tools/check-toolchain-baseline.sh --print    # emit a fresh baseline
#   WINOME/tools/check-toolchain-baseline.sh --warn     # report drift, exit 0
#   WINOME/tools/check-toolchain-baseline.sh --file X   # use an alternate baseline
#
# Exit status: 0 when every package matches, 1 on drift, 2 on usage error.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BASELINE="$ROOT/toolchain-baseline.txt"

MODE="verify"
while [ $# -gt 0 ]; do
  case "$1" in
    --print) MODE="print"; shift ;;
    --warn)  MODE="warn";  shift ;;
    --file)  BASELINE="${2:-}"; shift 2 ;;
    -h|--help) sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) printf 'unknown argument: %s\n' "$1" >&2; exit 2 ;;
  esac
done

# Packages that define the ABI/behaviour of the shipped shell. Keep this list in
# sync with toolchain-baseline.txt.
PACKAGES=(
  mingw-w64-ucrt-x86_64-gtk4
  mingw-w64-ucrt-x86_64-glib2
  mingw-w64-ucrt-x86_64-pango
  mingw-w64-ucrt-x86_64-cairo
  mingw-w64-ucrt-x86_64-gdk-pixbuf2
  mingw-w64-ucrt-x86_64-graphene
  mingw-w64-ucrt-x86_64-harfbuzz
  mingw-w64-ucrt-x86_64-freetype
  mingw-w64-ucrt-x86_64-fontconfig
  mingw-w64-ucrt-x86_64-libepoxy
  mingw-w64-ucrt-x86_64-librsvg
  mingw-w64-ucrt-x86_64-adwaita-icon-theme
  mingw-w64-ucrt-x86_64-gstreamer
  mingw-w64-ucrt-x86_64-gst-plugins-base
  mingw-w64-ucrt-x86_64-gst-plugins-bad-libs
  mingw-w64-ucrt-x86_64-sqlite
  mingw-w64-ucrt-x86_64-python
  mingw-w64-ucrt-x86_64-gcc
  mingw-w64-ucrt-x86_64-meson
  mingw-w64-ucrt-x86_64-ninja
  mingw-w64-ucrt-x86_64-pkgconf
  mingw-w64-ucrt-x86_64-binutils
)

query() {
  # pacman -Q prints "<name> <version>"; exit status is non-zero when absent.
  pacman -Q "$1" 2>/dev/null
}

if [ "$MODE" = "print" ]; then
  printf '# WINOME UCRT64 toolchain baseline -- regenerate with:\n'
  printf '#   WINOME/tools/check-toolchain-baseline.sh --print > toolchain-baseline.txt\n'
  for pkg in "${PACKAGES[@]}"; do
    line="$(query "$pkg")"
    if [ -n "$line" ]; then
      printf '%s\n' "$line"
    else
      printf '# MISSING %s\n' "$pkg" >&2
    fi
  done
  exit 0
fi

if [ ! -f "$BASELINE" ]; then
  printf ' [FAIL] baseline file not found: %s\n' "$BASELINE" >&2
  exit 2
fi

drift=0
missing=0
checked=0

printf '==> Comparing live UCRT64 environment against %s\n' "${BASELINE#$ROOT/}"

while read -r pkg want; do
  case "$pkg" in ''|'#'*) continue ;; esac
  [ -n "${want:-}" ] || continue
  checked=$((checked + 1))

  have_line="$(query "$pkg")"
  if [ -z "$have_line" ]; then
    printf ' [MISSING] %s (baseline %s)\n' "$pkg" "$want" >&2
    missing=$((missing + 1))
    drift=$((drift + 1))
    continue
  fi
  have="${have_line#* }"
  if [ "$have" = "$want" ]; then
    printf ' [ok] %s %s\n' "$pkg" "$have"
  else
    printf ' [DRIFT] %s: baseline %s, live %s\n' "$pkg" "$want" "$have" >&2
    drift=$((drift + 1))
  fi
done < "$BASELINE"

if [ "$checked" -eq 0 ]; then
  printf ' [FAIL] no packages parsed from %s\n' "$BASELINE" >&2
  exit 2
fi

if [ "$drift" -ne 0 ]; then
  printf '\n==> %d of %d packages drifted from the recorded baseline (%d missing)\n' \
    "$drift" "$checked" "$missing" >&2
  printf '    This build would link against different libraries than the ones\n' >&2
  printf '    the project is tested with. GTK/GLib drift has already caused a\n' >&2
  printf '    Win32 IME use-after-free to ship only from CI (GNOME/gtk!10411).\n' >&2
  printf '\n    Either install the recorded versions, or upgrade deliberately and\n' >&2
  printf '    commit a regenerated baseline:\n' >&2
  printf '      WINOME/tools/check-toolchain-baseline.sh --print > toolchain-baseline.txt\n' >&2
  if [ "$MODE" = "warn" ]; then
    printf '\n    (--warn: continuing anyway)\n' >&2
    exit 0
  fi
  exit 1
fi

printf '\n==> Toolchain matches the recorded baseline (%d packages)\n' "$checked"
