#!/usr/bin/env bash
# Downgrade runtime packages to the exact versions recorded in
# toolchain-baseline.txt.
#
# Why this exists
# ---------------
# MSYS2 only keeps the newest build of each package in its live repositories.
# Once GTK moved to 4.24.2, `pacman -Syu` could never produce the 4.22.4 the
# project is developed against, so the baseline gate failed on every CI run.
#
# The old builds do stay available on the MSYS2 archive mirror, so this script
# downloads the exact recorded package and installs it with `pacman -U`. That
# keeps CI byte-identical to the developer machine instead of letting CI build
# against a different GTK than the one that was tested.
#
# See toolchain-baseline.txt for why the project pins GTK 4.22.4 at all.
#
# Usage:
#   WINOME/tools/pin-toolchain.sh            # pin every runtime package
#   WINOME/tools/pin-toolchain.sh gtk4       # pin only matching package names
#   WINOME/tools/pin-toolchain.sh --check    # report, change nothing
#
# Exit codes: 0 all pinned, 1 something could not be pinned, 2 usage error.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BASELINE="$ROOT/toolchain-baseline.txt"
ARCHIVE="https://repo.msys2.org/mingw/ucrt64"

CHECK_ONLY=0
FILTER=""
for arg in "$@"; do
  case "$arg" in
    --check) CHECK_ONLY=1 ;;
    -h|--help) sed -n '2,24p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    -*) printf 'unknown option: %s\n' "$arg" >&2; exit 2 ;;
    *) FILTER="$arg" ;;
  esac
done

[ -f "$BASELINE" ] || { printf 'baseline not found: %s\n' "$BASELINE" >&2; exit 2; }

# Only the runtime section is pinned. Build tools are recorded for the record
# and intentionally left to track whatever the runner image provides.
in_runtime_section=0
pinned=0
failed=0
skipped=0

while IFS= read -r line; do
  line="${line%$'\r'}"
  case "$line" in
    '# --- runtime:'*) in_runtime_section=1; continue ;;
    '# --- build tools:'*) in_runtime_section=0; continue ;;
    '#'*|'') continue ;;
  esac
  [ "$in_runtime_section" -eq 1 ] || continue

  read -r pkg want <<<"$line"
  [ -n "${pkg:-}" ] || continue
  [ -n "${want:-}" ] || continue

  if [ -n "$FILTER" ] && [[ "$pkg" != *"$FILTER"* ]]; then
    continue
  fi

  have="$(pacman -Q "$pkg" 2>/dev/null | cut -d' ' -f2)"
  if [ "$have" = "$want" ]; then
    printf ' [ok]      %s %s\n' "$pkg" "$have"
    pinned=$((pinned + 1))
    continue
  fi

  if [ "$CHECK_ONLY" -eq 1 ]; then
    printf ' [needs]   %s want %s, have %s\n' "$pkg" "$want" "${have:-<absent>}"
    skipped=$((skipped + 1))
    continue
  fi

  pkgfile="${pkg}-${want}-any.pkg.tar.zst"
  url="${ARCHIVE}/${pkgfile}"
  dest="/var/cache/pacman/pkg/${pkgfile}"

  if [ ! -f "$dest" ]; then
    printf ' [fetch]   %s %s\n' "$pkg" "$want"
    if ! curl -fsSL --retry 3 --retry-delay 2 --max-time 300 -o "$dest.part" "$url"; then
      printf ' [FAIL]    %s: could not download %s\n' "$pkg" "$url" >&2
      rm -f "$dest.part"
      failed=$((failed + 1))
      continue
    fi
    mv "$dest.part" "$dest"
  fi

  printf ' [install] %s %s (was %s)\n' "$pkg" "$want" "${have:-<absent>}"
  if ! pacman -U --noconfirm --noprogressbar "$dest" >/dev/null 2>&1; then
    printf ' [FAIL]    %s: pacman -U rejected %s\n' "$pkg" "$pkgfile" >&2
    failed=$((failed + 1))
    continue
  fi

  now="$(pacman -Q "$pkg" 2>/dev/null | cut -d' ' -f2)"
  if [ "$now" = "$want" ]; then
    pinned=$((pinned + 1))
  else
    printf ' [FAIL]    %s: after install have %s, want %s\n' "$pkg" "${now:-<absent>}" "$want" >&2
    failed=$((failed + 1))
  fi
done < "$BASELINE"

if [ "$CHECK_ONLY" -eq 1 ]; then
  printf '\n==> %d package(s) already match, %d need pinning\n' "$pinned" "$skipped"
  [ "$skipped" -eq 0 ] || exit 1
  exit 0
fi

if [ "$failed" -ne 0 ]; then
  printf '\n==> %d package(s) pinned, %d FAILED\n' "$pinned" "$failed" >&2
  printf '    The MSYS2 archive may have dropped an old build. Either restore it\n' >&2
  printf '    or update toolchain-baseline.txt deliberately.\n' >&2
  exit 1
fi

printf '\n==> %d runtime package(s) pinned to the recorded baseline\n' "$pinned"
