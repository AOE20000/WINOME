#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Scans inline bilingual calls (`tr("en", "zh")`, `i18n_bind_*`) across src/
# and settings/, reports translation coverage for i18n/locales/*.json, and can
# export a ready-to-edit external locale JSON template.

import argparse
import json
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Match C++ string literal (including escaped quotes / backslashes), supporting
# adjacent string literal concatenation across whitespace/newlines.
STR_LIT = r'"(?:\\.|[^"\\])*"'
STR_EXPR = rf'(?:{STR_LIT}(?:\s*{STR_LIT})*)'

PATTERNS = [
    # winome::tr("en", "zh"), ctx->tr("en", "zh"), tr("en", "zh")
    re.compile(
        rf'(?<![A-Za-z0-9_])(?:winome::|ctx->|s->ctx->|bind->ctx->|st->ctx->)?tr\s*\(\s*({STR_EXPR})\s*,\s*({STR_EXPR})\s*\)',
        re.MULTILINE,
    ),
    # winome::i18n_bind_*(widget, "en", "zh")
    re.compile(
        rf'i18n_bind_(?:label|tooltip|button_label|entry_placeholder)\s*\(\s*[^,]+,\s*({STR_EXPR})\s*,\s*({STR_EXPR})\s*\)',
        re.MULTILINE,
    ),
]


def unescape_cpp_string_expr(expr: str) -> str:
    parts = re.findall(STR_LIT, expr)
    out = []
    for raw in parts:
        # Strip surrounding quotes and decode standard C++ escapes safely.
        inner = raw[1:-1]
        # Decode \uXXXX, \n, \t, \", \\ via json.loads on each literal.
        try:
            out.append(json.loads(f'"{inner}"'))
        except json.JSONDecodeError:
            out.append(inner.replace('\\"', '"').replace('\\\\', '\\'))
    return ''.join(out)


def extract_keys() -> dict[str, str]:
    keys: dict[str, str] = {}
    # 1. Include built-in shared extension glossary entries from winome-i18n.cpp.
    glossary_file = ROOT / 'i18n' / 'winome-i18n.cpp'
    if glossary_file.is_file():
        gtext = glossary_file.read_text(encoding='utf-8', errors='replace')
        gblock = re.search(r'kBuiltinGlossary\[\]\s*=\s*\{(.*?)\n\};', gtext, re.DOTALL)
        if gblock:
            pair_re = re.compile(rf'\{{\s*({STR_LIT})\s*,\s*({STR_LIT})\s*\}}')
            for m in pair_re.finditer(gblock.group(1)):
                en = unescape_cpp_string_expr(m.group(1))
                zh = unescape_cpp_string_expr(m.group(2))
                if en and en not in keys:
                    keys[en] = zh

    # 2. Scan inline bilingual tr() / i18n_bind_* calls across src/ and settings/.
    for sub in ('src', 'settings'):
        base = ROOT / sub
        if not base.is_dir():
            continue
        for path in sorted(base.rglob('*')):
            if path.suffix not in ('.cpp', '.h'):
                continue
            text = path.read_text(encoding='utf-8', errors='replace')
            for pat in PATTERNS:
                for m in pat.finditer(text):
                    en = unescape_cpp_string_expr(m.group(1))
                    zh = unescape_cpp_string_expr(m.group(2))
                    if en and en not in keys:
                        keys[en] = zh
    return keys


def load_locale_json(path: Path) -> dict[str, str]:
    raw = json.loads(path.read_text(encoding='utf-8-sig'))
    return {
        k: v for k, v in raw.items()
        if isinstance(k, str) and isinstance(v, str) and not k.startswith('_') and v
    }


def main() -> int:
    parser = argparse.ArgumentParser(
        description='Inspect WINOME inline i18n keys and export external locale JSON templates.'
    )
    parser.add_argument(
        '--export-template',
        metavar='PATH',
        help='Write a ready-to-translate JSON template (keys = English, values = Simplified Chinese reference).',
    )
    parser.add_argument(
        '--missing',
        metavar='LOCALE',
        help='List missing keys for a specific locale under i18n/locales/<LOCALE>.json.',
    )
    args = parser.parse_args()

    keys = extract_keys()
    print(f'Extracted {len(keys)} unique inline bilingual keys from src/ and settings/.')

    if args.export_template:
        out_obj: dict[str, object] = {
            '_meta': {
                'name': 'Language Native Name (e.g. Français)',
                'english_name': 'Language English Name (e.g. French)',
                'fallback': 'en',
            }
        }
        for en, zh in keys.items():
            out_obj[en] = zh
        out_path = Path(args.export_template)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(
            json.dumps(out_obj, ensure_ascii=False, indent=2) + '\n',
            encoding='utf-8',
        )
        print(f'Wrote template ({len(keys)} keys) to {out_path}')
        return 0

    locales_dir = ROOT / 'i18n' / 'locales'
    if args.missing:
        loc_path = locales_dir / f'{args.missing}.json'
        if not loc_path.is_file():
            print(f'Locale file not found: {loc_path}', file=sys.stderr)
            return 1
        existing = load_locale_json(loc_path)
        missing = [(en, zh) for en, zh in keys.items() if en not in existing]
        print(f'{args.missing}: {len(existing)}/{len(keys)} translated, {len(missing)} missing.')
        for en, zh in missing:
            print(f'  {en!r}  ->  {zh!r}')
        return 0

    if locales_dir.is_dir():
        for loc_file in sorted(locales_dir.glob('*.json')):
            cat = load_locale_json(loc_file)
            matched = sum(1 for k in keys if k in cat)
            pct = (matched * 100.0 / len(keys)) if keys else 100.0
            extra = len(cat) - matched
            print(
                f'  {loc_file.stem:8s}: {matched:4d}/{len(keys)} ({pct:5.1f}%)'
                + (f'  [+{extra} extra keys]' if extra > 0 else '')
            )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
