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
# Two classes of package are tracked, because they fail differently:
#
#   runtime  Libraries linked into the shipped shell. These decide binary
#            behaviour -- a GTK point release once shipped a Win32 IME
#            use-after-free (GNOME/gtk!10411) that crashed only the CI build.
#            Any mismatch is fatal.
#
#   build    Compilers and generators. A patch bump here does not change what
#            the shell does at runtime, and pinning them exactly would make the
#            gate fail on harmless runner-image refreshes. Mismatches are
#            reported but do not fail the build.
#
# Usage:
#   WINOME/tools/check-toolchain-baseline.sh            # verify, exit 1 on runtime drift
#   WINOME/tools/check-toolchain-baseline.sh --print    # emit a fresh baseline
#   WINOME/tools/check-toolchain-baseline.sh --warn     # report drift, always exit 0
#   WINOME/tools/check-toolchain-baseline.sh --file X   # use an alternate baseline
#
# Exit status: 0 when runtime packages match, 1 on runtime drift, 2 on usage error.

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
    -h|--help) sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) printf 'unknown argument: %s\n' "$1" >&2; exit 2 ;;
  esac
done

# Libraries whose version decides the behaviour of the shipped binary.
RUNTIME_PACKAGES=(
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
)

# Compilers and code generators: tracked for the record, not gated.
BUILD_PACKAGES=(
  mingw-w64-ucrt-x86_64-gcc
  mingw-w64-ucrt-x86_64-binutils
  mingw-w64-ucrt-x86_64-meson
  mingw-w64-ucrt-x86_64-ninja
  mingw-w64-ucrt-x86_64-pkgconf
  mingw-w64-ucrt-x86_64-python
)

query() {
  # pacman -Q prints "<name> <version>"; exit status is non-zero when absent.
  pacman -Q "$1" 2>/dev/null
}

is_build_pkg() {
  local candidate="$1" p
  for p in "${BUILD_PACKAGES[@]}"; do
    [ "$p" = "$candidate" ] && return 0
  done
  return 1
}

if [ "$MODE" = "print" ]; then
  printf '# WINOME UCRT64 toolchain baseline -- regenerate with:\n'
  printf '#   WINOME/tools/check-toolchain-baseline.sh --print > toolchain-baseline.txt\n'
  for pkg in "${RUNTIME_PACKAGES[@]}" "${BUILD_PACKAGES[@]}"; do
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

runtime_drift=0
build_drift=0
missing=0
checked=0

printf '==> Comparing live UCRT64 environment against %s\n' "${BASELINE#$ROOT/}"

while read -r pkg want; do
  case "$pkg" in ''|'#'*) continue ;; esac
  [ -n "${want:-}" ] || continue
  # Git may check this file out with CRLF line endings (core.autocrlf), which
  # leaves a trailing \r on $want and would make every package look drifted.
  want="${want%$'\r'}"
  pkg="${pkg%$'\r'}"
  checked=$((checked + 1))

  have_line="$(query "$pkg")"
  if [ -z "$have_line" ]; then
    printf ' [MISSING] %s (baseline %s)\n' "$pkg" "$want" >&2
    missing=$((missing + 1))
    # A missing runtime library is fatal; a missing build tool is not.
    if is_build_pkg "$pkg"; then
      build_drift=$((build_drift + 1))
    else
      runtime_drift=$((runtime_drift + 1))
    fi
    continue
  fi
  have="${have_line#* }"
  if [ "$have" = "$want" ]; then
    printf ' [ok] %s %s\n' "$pkg" "$have"
  elif is_build_pkg "$pkg"; then
    printf ' [build-drift] %s: baseline %s, live %s (not gated)\n' \
      "$pkg" "$want" "$have"
    build_drift=$((build_drift + 1))
  else
    printf ' [DRIFT] %s: baseline %s, live %s\n' "$pkg" "$want" "$have" >&2
    runtime_drift=$((runtime_drift + 1))
  fi
done < "$BASELINE"

if [ "$checked" -eq 0 ]; then
  printf ' [FAIL] no packages parsed from %s\n' "$BASELINE" >&2
  exit 2
fi

if [ "$build_drift" -ne 0 ]; then
  printf '\n [note] %d build-tool package(s) differ from the baseline.\n' \
    "$build_drift" >&2
  printf '        These do not change runtime behaviour, so they are not gated.\n' >&2
fi

if [ "$runtime_drift" -ne 0 ]; then
  printf '\n==> %d runtime package(s) drifted from the recorded baseline (%d missing)\n' \
    "$runtime_drift" "$missing" >&2
  printf '    This build would link against different libraries than the ones\n' >&2
  printf '    the project is tested with. GTK/GLib drift has already caused a\n' >&2
  printf '    Win32 IME use-after-free to ship only from CI (GNOME/gtk!10411).\n' >&2
  printf '\n    Live UCRT64 versions (paste the relevant lines when reporting):\n' >&2
  pacman -Q 2>/dev/null | grep '^mingw-w64-ucrt-x86_64-' | LC_ALL=C sort | sed 's/^/      /' >&2 || true
  printf '\n    Either install the recorded versions, or upgrade deliberately and\n' >&2
  printf '    commit a regenerated baseline:\n' >&2
  printf '      WINOME/tools/check-toolchain-baseline.sh --print > toolchain-baseline.txt\n' >&2
  if [ "$MODE" = "warn" ]; then
    printf '\n    (--warn: continuing anyway)\n' >&2
    exit 0
  fi
  exit 1
fi

printf '\n==> Runtime toolchain matches the recorded baseline (%d packages checked)\n' \
  "$checked"
