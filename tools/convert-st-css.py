#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Translate GNOME Shell (St) CSS into a GTK4-compatible stylesheet.
# St-specific properties that GTK4 does not understand are mapped to their
# GTK4 equivalents; unmappable ones are dropped (the C++ host applies them
# via extracted tokens instead).

import re
import sys

# Default accent colors. -st-accent-color / -st-accent-fg-color are runtime
# variables in St (read from the GTK theme); we substitute fixed values.
ACCENT_COLOR = '#3584e4'
ACCENT_FG_COLOR = '#ffffff'

# -st-accent-* variables -> replacement color.
ACCENT_VARS = {
    '-st-accent-color': ACCENT_COLOR,
    '-st-accent-fg-color': ACCENT_FG_COLOR,
}

# Properties to map St -> GTK4 (value kept as-is).
#
# St's `width`/`height` are minima, so they become GTK4's min-*. The max-* forms
# must map to max-*, NOT to min-*: mapping them to min- silently deleted the
# upper bound, so `.quick-toggle { min-width: 12em; max-width: 12em }` — GNOME's
# fixed-width toggle grid — collapsed into two min-width rules and every capsule
# grew to fit its label. That is what broke the panel's visual rhythm.
RENAME = {
    'height': 'min-height',
    'width': 'min-width',
    'icon-shadow': 'filter',
}

# -natural-hpadding: X -> padding-left/right: X (expanded to two decls).
EXPAND = {
    '-natural-hpadding': ('padding-left', 'padding-right'),
}

# Properties to drop entirely (GTK4 has no equivalent; handled by tokens
# or code, or are St drawing primitives we do not support yet).
DROP = set([
    '-minimum-hpadding', 'icon-size', 'spacing', 'spacing-rows',
    'spacing-columns', 'row-spacing', 'column-spacing', 'max-row-spacing',
    'max-column-spacing', 'page-padding-top', 'page-padding-right',
    'page-padding-bottom', 'page-padding-left', 'text-align',
    'link-color', 'selected-color', 'selection-background-color',
    'warning-color', 'success-color', 'error-color', 'caret-color',
    'caret-size', 'visible-width', 'offset-y', '-arrow-background-color',
    '-arrow-base', '-arrow-border-color', '-arrow-border-radius',
    '-arrow-border-width', '-arrow-rise', '-barlevel-active-background-color',
    '-barlevel-background-color', '-barlevel-height',
    '-barlevel-overdrive-color', '-barlevel-overdrive-separator-width',
    '-boxpointer-gap', '-pie-background-color', '-pie-border-color',
    '-pie-border-width', '-slider-handle-radius', '-st-hfade-offset',
    '-st-vfade-offset', '-st-icon-style', '-y-offset', 'max-width',
    'max-height', 'background-gradient-start', 'background-gradient-end',
    'background-gradient-direction',
])


# --- St color function evaluation (delegated to st-css-eval) ---
#
# Color math is done by the st-css-eval tool, which links the extracted St
# engine (st-theme-node.c) so the results are bit-exact with GNOME. We no
# longer reimplement st-mix/st-lighten/... in Python.

import atexit
import os
import shutil
import subprocess
import tempfile

ST_CSS_EVAL = os.environ.get(
    'ST_CSS_EVAL',
    os.path.join(os.path.dirname(os.path.abspath(__file__)),
                 '..', 'build', 'st-compat', 'st-css-eval.exe'))

_RESOLVED_EVAL_BIN = None
_STAGED_EVAL_DIR = None
_COLOR_EXPR_CACHE = {}


def _cleanup_staged_eval_dir():
    global _STAGED_EVAL_DIR
    if _STAGED_EVAL_DIR and os.path.isdir(_STAGED_EVAL_DIR):
        shutil.rmtree(_STAGED_EVAL_DIR, ignore_errors=True)
        _STAGED_EVAL_DIR = None


atexit.register(_cleanup_staged_eval_dir)


def _probe_eval_bin(exe_path):
    if not exe_path or not os.path.isfile(exe_path):
        return False
    try:
        res = subprocess.run(
            [exe_path, 'st-mix(#ffffff, #36363a, 9%)'],
            capture_output=True, text=True, timeout=5)
        out = res.stdout.strip()
        return res.returncode == 0 and (out.startswith('#') or out.startswith('rgb'))
    except (subprocess.SubprocessError, OSError):
        return False


def _get_eval_bin():
    global _RESOLVED_EVAL_BIN, _STAGED_EVAL_DIR
    if _RESOLVED_EVAL_BIN is not None:
        return _RESOLVED_EVAL_BIN

    if _probe_eval_bin(ST_CSS_EVAL):
        _RESOLVED_EVAL_BIN = ST_CSS_EVAL
        return _RESOLVED_EVAL_BIN

    # On Windows, binaries sitting inside a Low-Mandatory-Level workspace can
    # fail DLL init (0xC0000142) when invoked in-place. Copy to TMP (shutil.copyfile
    # creates a fresh file inheriting TMP's standard security descriptor).
    if os.path.isfile(ST_CSS_EVAL):
        tmp_base = os.environ.get('TMP') or os.environ.get('TEMP') or tempfile.gettempdir()
        os.makedirs(tmp_base, exist_ok=True)
        _STAGED_EVAL_DIR = tempfile.mkdtemp(prefix='winome-st-eval-', dir=tmp_base)
        staged = os.path.join(_STAGED_EVAL_DIR, os.path.basename(ST_CSS_EVAL))
        shutil.copyfile(ST_CSS_EVAL, staged)
        try:
            os.chmod(staged, 0o755)
        except OSError:
            pass
        if _probe_eval_bin(staged):
            _RESOLVED_EVAL_BIN = staged
            return _RESOLVED_EVAL_BIN

    raise RuntimeError(f'st-css-eval executable unusable: {ST_CSS_EVAL}')


def eval_color_expr(expr):
    """Evaluate a St color expression via the st-css-eval tool."""
    expr = expr.strip()
    # Fast path for plain hex / rgba / transparent (no need to spawn).
    if re.match(r'^#[0-9a-fA-F]{3,8}$', expr) or \
       re.match(r'^rgba?\(', expr) or expr == 'transparent':
        return expr

    cached = _COLOR_EXPR_CACHE.get(expr)
    if cached is not None:
        return cached

    exe = _get_eval_bin()
    res = subprocess.run([exe, expr],
                         capture_output=True, text=True,
                         timeout=5, check=True)
    out = res.stdout.strip()
    if not out:
        raise RuntimeError(f'st-css-eval returned empty output for {expr!r}')
    _COLOR_EXPR_CACHE[expr] = out
    return out


def split_args(s):
    """Split a function argument string by top-level commas."""
    args = []
    depth = 0
    cur = ''
    for c in s:
        if c == '(':
            depth += 1
            cur += c
        elif c == ')':
            depth -= 1
            cur += c
        elif c == ',' and depth == 0:
            args.append(cur.strip())
            cur = ''
        else:
            cur += c
    if cur.strip():
        args.append(cur.strip())
    return args


def find_color_expr_end(s, start):
    """Given a string and the start of 'st-xxx(...)', return the index just
    past the matching close paren (handles nesting)."""
    depth = 0
    i = start
    while i < len(s):
        if s[i] == '(':
            depth += 1
        elif s[i] == ')':
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return len(s)


def eval_color_value(value):
    """Evaluate any st-*() color functions and -st-accent-* in a value."""
    out = []
    i = 0
    while i < len(value):
        # Match 'st-name('
        m = re.match(r'st-[a-z]+\(', value[i:])
        if m:
            end = find_color_expr_end(value, i + m.end() - 1)
            expr = value[i:end]
            out.append(eval_color_expr(expr))
            i = end
            continue
        # Match '-st-accent-*'
        matched = False
        for var in ACCENT_VARS:
            if value[i:].startswith(var):
                out.append(eval_color_expr(var))
                i += len(var)
                matched = True
                break
        if matched:
            continue
        out.append(value[i])
        i += 1
    return ''.join(out)


# St pseudo-classes that GTK4 names differently.
PSEUDO_CLASS_MAP = {
    ':insensitive': ':disabled',
}

# St element types -> GTK4 CSS node names. The stylesheet is full of
# element selectors such as "StBoxLayout" / "StIcon" / "StLabel"; GTK4 does
# not know those GTypes, so without this map the rules silently never match.
# Each St type maps to the GTK4 widget that plays its role.
ST_ELEMENT_MAP = {
    'StBoxLayout': 'box',
    'StIcon': 'image',
    'StLabel': 'label',
    'StButton': 'button',
    'StEntry': 'entry',
    'StScrollBar': 'scrollbar',
    'StScrollView': 'scrolledwindow',
    'StBin': 'box',
}


def map_element_selectors(selector):
    """Rewrite St element names in a selector to their GTK4 equivalents.

    Only standalone tokens (not part of a class like ".StIcon" or an
    attribute) are replaced.
    """
    import re
    for st_name, gtk_name in ST_ELEMENT_MAP.items():
        selector = re.sub(r'(?<![.\w-])' + st_name + r'(?=\b)',
                          gtk_name, selector)
    return selector

# Override appended to the output: disable GtkButton's default Adwaita gradient
# background for the panel buttons, so only the GNOME highlight (translated to
# background-color from the box-shadow fill) is used.
#
# The clock-display button uses GNOME's $highlighted_child pattern: the button
# itself has no fill and the highlight lives on the .clock child. GNOME relies
# on !important to enforce that; we re-assert it here with later, more specific
# rules.
#
# NOTE: the `background` shorthand is NOT parsed by GTK4's CSS engine, so we
# must use the longhand `background-image: none` (the default GtkButton fill is
# a background-image gradient, which would otherwise paint over our
# background-color highlight).
GTK4_BUTTON_OVERRIDE = """
#panel .panel-button {
  background-image: none;
  background-color: transparent;
  background-clip: padding-box;
  outline: none;
  transition-property: background-color;
  transition-duration: 150ms;
  transition-timing-function: ease;
}
#panel .panel-button:hover,
#panel .panel-button:active,
#panel .panel-button:checked,
#panel .panel-button:focus {
  background-image: none;
}
#panel .panel-button.clock-display,
#panel .panel-button.clock-display:hover,
#panel .panel-button.clock-display:active,
#panel .panel-button.clock-display:checked,
#panel .panel-button.clock-display:focus,
#panel .panel-button.clock-display:active:hover,
#panel .panel-button.clock-display:checked:hover {
  background-image: none;
  background-color: transparent;
  border: none;
}
#panel .panel-button.clock-display .clock {
  border: 3px solid transparent;
  border-radius: 999px;
  background-clip: padding-box;
  transition-property: background-color;
  transition-duration: 150ms;
  transition-timing-function: ease;
}

/* GTK4's default button theme draws its background via a background-image
   gradient (not background-color), so GNOME's background-color colors are
   painted over but hidden. Clear the default gradient on GNOME-styled
   controls so the GNOME background-color shows through. */
.quick-toggle.button,
.quick-toggle-has-menu .quick-toggle-menu-button,
.quick-slider,
.icon-button,
.quick-settings-system-item .icon-button {
  background-image: none;
  border: none;
}
.quick-toggle-has-menu,
.quick-toggle-has-menu:hover,
.quick-toggle-has-menu:active,
.quick-toggle-has-menu:checked,
.quick-toggle-has-menu:focus,
.quick-toggle-has-menu:focus-visible {
  background-image: none;
  background-color: transparent;
  border: none;
  box-shadow: none;
  outline: none;
}
/* GNOME draws a focus ring only for keyboard navigation. GTK4's :focus also
   matches mouse clicks, so strip the box-shadow on plain :focus and keep it
   only on :focus-visible (keyboard focus). */
.quick-toggle.button:focus,
.quick-toggle-has-menu .quick-toggle-menu-button:focus,
.icon-button:focus,
.quick-settings-system-item .icon-button:focus {
  box-shadow: none;
  outline: none;
}
.quick-toggle.button:focus-visible,
.quick-toggle-has-menu .quick-toggle-menu-button:focus-visible,
.icon-button:focus-visible,
.quick-settings-system-item .icon-button:focus-visible {
  box-shadow: inset 0 0 0 2px @winome_focus_ring;
  outline: none;
}
.quick-toggle > box {
  /* Native: .quick-toggle > StBoxLayout { padding: 0 12px; } plus the :ltr
     rule (dropped by the conversion) adding 15px on the left. */
  padding: 0 12px 0 15px;
}
/* The inner toggle of a has-menu toggle shrinks to its content width (native
   sets min-width: auto, which the conversion drops because GTK4 rejects
   'auto'), while keeping the 3.273em capsule height. */
.quick-toggle-has-menu .quick-toggle {
  min-width: 0;
}
/* Native has-menu inner-toggle box: padding-right 0.6135em (9px). */
.quick-toggle-has-menu .quick-toggle > box {
  padding-right: 9px;
}
/* The has-menu toggle is one continuous capsule split by the 1px separator:
   the left .quick-toggle is rounded only on its outer (left) corners and the
   ">" .quick-toggle-menu-button only on its right, so their join is square.
   Native does this with the :ltr rules, which the conversion drops. */
.quick-toggle-has-menu .quick-toggle {
  border-radius: 999px 0 0 999px;
}
.quick-toggle-has-menu .quick-toggle-menu-button {
  border-radius: 0 999px 999px 0;
}
/* GtkButton adds its own padding on top of the GNOME padding. Native has no
   padding on the buttons themselves (it lives in the inner box), so strip it;
   otherwise a has-menu toggle renders wider/taller than a plain toggle. */
.quick-toggle-has-menu .quick-toggle-separator {
  margin: 0;
  border: none;
  min-width: 1px;
}
.quick-toggle-has-menu {
  padding: 0;
}

/* Upstream .quick-toggle-menu is non-reactive (StBoxLayout), so hover/active
   from the shared %tile rule never fires there; in GTK4 every GtkBox gets
   :hover on pointer entry. Keep the drawer container calm on pointer hover. */
.quick-toggle-menu,
.quick-toggle-menu:hover,
.quick-toggle-menu:active,
.quick-toggle-menu:focus,
.quick-toggle-menu:focus:hover,
.quick-toggle-menu:active:hover,
.quick-toggle-menu:active:focus {
  background-color: #3c3c40;
  border: 1px solid rgba(255, 255, 255, 0.06);
  box-shadow: 0 2px 8px rgba(0, 0, 0, 0.28);
  outline: none;
}
/* Non-active grid rows dim softly while an inline QuickToggleMenu drawer is open.
   Give the grid children an opacity transition on their resting selector too
   so un-dimming smoothly reverses instead of snapping back to 1.0 on close. */
.quick-settings-grid > .quick-settings-system-item,
.quick-settings-grid > .quick-slider,
.quick-settings-grid > .quick-toggle,
.quick-settings-grid > .quick-toggle-has-menu {
  transition-property: background-color, color, border-color, box-shadow, opacity;
  transition-duration: 200ms;
  transition-timing-function: ease-out;
}
.quick-settings-grid .quick-settings-dimmed {
  opacity: 0.4;
}

/* Quick slider: rendered by the custom WinomeQuickSlider widget (GNOME
   trough rgba(255,255,255,0.15), accent #3584e4 highlight, 18px white
   handle). The .slider-bin padding/radius comes from the converted theme. */

/* Icon buttons (battery/volume/brightness round buttons) use the GNOME %button
   dark-grey fill; their exact colors and circular radius come from the
   converted stylesheet (evaluated bit-exactly via st-css-eval). */

/* The quick-settings / calendar popovers are custom borderless toplevels
   (see shell-panel.cpp): the window is transparent and a wrapper card carries
   the GNOME dark background, matching .popup-menu-content.quick-settings
   (background + 1px border + drop shadow; border-radius is .quick-settings'
   36px, which overrides popup-menu-content's 20px). The shadow-wrap leaves
   room for the drop shadow. The popover is a separate toplevel window, so the
   Cantarell 11pt font is re-asserted here for the same em resolution as GNOME
   (applied via the shared font map). */
window.quick-settings-popover-window {
  background-color: transparent;
}
.quick-settings-popover-shadow-wrap {
  padding: 4px 16px 20px 16px;
}
.quick-settings-popover-card {
  background-color: #36363a;
  color: #ffffff;
  border-radius: 36px;
  border: 1px solid #424247;
  box-shadow: 0 6px 18px 0 rgba(0, 0, 0, 0.45), 0 1px 4px 0 rgba(0, 0, 0, 0.28);
  font: 11pt "Cantarell";
  transition-property: background-color, border-color;
  transition-duration: 200ms;
  transition-timing-function: ease-out;
}
/* Dim the Quick Settings card backdrop when an inline collapsible menu drawer
   is expanded (matching GNOME Shell QuickSettings menu-open backdrop shade). */
.quick-settings-popover-card.quick-settings-menu-open {
  background-color: #222226;
  border-color: #2e2e33;
}
/* The calendar popover keeps its own radius (.datemenu-popover) plus outer
   padding matching upstream .popup-menu-content (16px around #calendarArea). */
.quick-settings-popover-card.datemenu-card {
  border-radius: 30px;
  padding: 14px;
}
/* The quick-settings box itself adds the GNOME 18px padding. */
.quick-settings {
  padding: 18px;
}

/* Panel font: the bundled Cantarell (GNOME's default UI font) at 11pt, so
   every em value in the stylesheet (panel height, workspace-dot, paddings)
   resolves to the same pixel size as GNOME Shell computes it. Backdrop fade
   (#000000 <-> #222226) is driven frame-locked by overview.cpp via
   WinomePanelLayout::snapshot rather than an independent CSS clock. */
#panel {
  font: 11pt "Cantarell";
  transition: none;
}

/* Opaque #222226 panel over the Activities overview, matching native
   #overviewGroup's #222226 backdrop. */
#panel.overview {
  background-color: #222226;
}

/* In-host Activities overview toplevel (layering: popover > panel >
   overview > apps > wallpaper). Opaque #222226, exactly like the native
   #overviewGroup: the overview is dark everywhere outside the wallpaper
   rect, so any region not yet rendered by GTK (e.g. a frame between a
   surface resize and the first paint) shows the overview's own color
   instead of the desktop behind it. The font mirrors the St theme context
   so every em value (search-entry 24em width, caption, dash) resolves
   exactly like St's "Sans 11" at 96dpi. */
window.winome-overview {
  background-color: #222226;
  font: 11pt "Cantarell";
}

/* The overview chrome windows (window-close button, hover app icon) are
   borderless transparent toplevels layered above the DWM thumbnails. */
window.winome-overview-chrome {
  background-color: transparent;
  font: 11pt "Cantarell";
}

/* Search entry: strip GTK4 Default-dark entry border/gradient/min-height bleed
   and match GNOME Shell's borderless dark pill (.search-entry in _search-entry.scss). */
entry.search-entry {
  background-image: none;
  border-image: none;
  border: none;
  outline: none;
  box-shadow: none;
  border-radius: 999px;
  min-height: 0;
  padding: 7px 14px;
  margin-top: 12px;
  margin-bottom: 6px;
  background-color: #35353a;
  color: rgba(250, 250, 251, 0.7);
  transition-property: background-color, color, box-shadow;
  transition-duration: 150ms;
}
entry.search-entry placeholder {
  color: rgba(250, 250, 251, 0.65);
}
entry.search-entry image {
  -gtk-icon-size: 16px;
  padding: 0 4px;
  color: rgba(250, 250, 251, 0.65);
}
entry.search-entry:hover:not(:focus-within),
entry.search-entry.search-dormant:hover {
  background-color: #3f3f45;
  color: #fafafb;
}
entry.search-entry:hover:not(:focus-within) placeholder,
entry.search-entry:hover:not(:focus-within) image,
entry.search-entry.search-dormant:hover placeholder,
entry.search-entry.search-dormant:hover image {
  color: rgba(250, 250, 251, 0.88);
}
entry.search-entry:focus:not(.search-dormant),
entry.search-entry:focus-within:not(.search-dormant),
entry.search-entry.search-active {
  background-color: #3e4048;
  color: #fafafb;
  border: none;
  outline: none;
  box-shadow: inset 0 0 0 2px @winome_focus_ring;
}
entry.search-entry:focus:not(.search-dormant) image,
entry.search-entry:focus-within:not(.search-dormant) image,
entry.search-entry.search-active image {
  color: #fafafb;
}
entry.search-entry:focus:not(.search-dormant) placeholder,
entry.search-entry:focus-within:not(.search-dormant) placeholder {
  color: rgba(250, 250, 251, 0.55);
}
entry.search-entry.search-dormant text {
  caret-color: transparent;
}

/* .panel-button horizontal padding mirrors -natural-hpadding: 12px (the St
   property is dropped by the conversion). Strip the default button padding
   and focus ring so only the GNOME highlight (translated to background-color)
   shows. */
#panel .panel-button {
  padding: 0 12px;
  min-height: 0;
  border: 3px solid transparent;
  border-radius: 999px;
  background-clip: padding-box;
  outline: none;
  box-shadow: none;
}
#panel .panel-button:focus,
#panel .panel-button:focus-visible {
  outline: none;
  box-shadow: none;
}

/* GNOME keeps a panel button highlighted (:active / :overview) while its menu
   or the Activities overview / App Grid is open; GTK4 clears :active when the
   mouse is released. The host toggles "open" for popup menus while
   #panelActivities paints its 3px-inset pill and continuous workspace dots in
   lockstep with overview.cpp. Keep every panel button's pill color, inset
   (via border: 3px solid transparent + background-clip: padding-box), and
   opacity curve (0.17 hover / 0.28 active-open / 0.32 open:hover) aligned 1:1
   with #panelActivities. */
#panel .panel-button:not(.clock-display):hover {
  background-color: rgba(250, 250, 251, 0.17);
}
#panel .panel-button:not(.clock-display):active,
#panel .panel-button:not(.clock-display):checked,
#panel .panel-button:not(.clock-display).open {
  background-color: rgba(250, 250, 251, 0.28);
}
#panel .panel-button:not(.clock-display):active:hover,
#panel .panel-button:not(.clock-display):checked:hover,
#panel .panel-button:not(.clock-display).open:hover {
  background-color: rgba(250, 250, 251, 0.32);
}
#panel .panel-button#panelActivities,
#panel .panel-button#panelActivities:hover,
#panel .panel-button#panelActivities:active,
#panel .panel-button#panelActivities:checked,
#panel .panel-button#panelActivities:focus,
#panel .panel-button#panelActivities.open,
#panel .panel-button#panelActivities.overview,
#panel.overview .panel-button#panelActivities,
#panel.overview .panel-button#panelActivities:hover {
  padding: 0;
  border: none;
  background-color: transparent;
  background-image: none;
  box-shadow: none;
  transition: none;
}
#panel .panel-button.clock-display:hover .clock {
  background-color: rgba(250, 250, 251, 0.17);
}
#panel .panel-button.clock-display:active .clock,
#panel .panel-button.clock-display:checked .clock,
#panel .panel-button.clock-display.open .clock {
  background-color: rgba(250, 250, 251, 0.28);
}
#panel .panel-button.clock-display:active:hover .clock,
#panel .panel-button.clock-display:checked:hover .clock,
#panel .panel-button.clock-display.open:hover .clock {
  background-color: rgba(250, 250, 251, 0.32);
}

/* Strip GTK4 Default-dark button gradient/border bleed on GNOME UI controls
   whose upstream St selectors only set background-color/border-radius, and
   suppress focus rings when focus is not keyboard-visible. */
.calendar .calendar-day,
.calendar .calendar-month-header .pager-button,
.datemenu-today-button,
.events-button,
.world-clocks-button,
.weather-button,
.message,
.message .message-header .message-close-button,
.message .message-header .message-expand-button,
.message-media-control,
.message-list-clear-button,
.overview-tile,
.page-navigation-arrow,
.page-indicator,
.modal-dialog-button,
.cancel-button,
.window-close {
  background-image: none;
  border-image: none;
  border-style: none;
}
.calendar .calendar-day:focus:not(:focus-visible),
.calendar .calendar-month-header .pager-button:focus:not(:focus-visible),
.datemenu-today-button:focus:not(:focus-visible),
.events-button:focus:not(:focus-visible),
.world-clocks-button:focus:not(:focus-visible),
.weather-button:focus:not(:focus-visible),
.message:focus:not(:focus-visible),
.message .message-header .message-close-button:focus:not(:focus-visible),
.message .message-header .message-expand-button:focus:not(:focus-visible),
.message-media-control:focus:not(:focus-visible),
.message-list-clear-button:focus:not(:focus-visible),
.overview-tile:focus:not(:focus-visible),
.page-navigation-arrow:focus:not(:focus-visible),
.page-indicator:focus:not(:focus-visible),
.modal-dialog-button:focus:not(:focus-visible),
.cancel-button:focus:not(:focus-visible),
.window-close:focus:not(:focus-visible) {
  outline-style: none;
  outline-width: 0;
  box-shadow: none;
}

/* Override GTK4 Default/Default-dark hardcoded blue focus outline colors so
   every keyboard focus outline follows the active WINOME accent color. */
*:focus-visible,
button:focus:focus-visible,
switch:focus:focus-visible,
checkbutton:focus:focus-visible,
row:focus:focus-visible,
label:focus:focus-visible,
link:focus:focus-visible,
scale:focus:focus-visible > trough,
entry:focus-within,
spinbutton:focus-within:not(.vertical),
spinbutton.vertical > text:focus-within,
flowbox > flowboxchild:focus:focus-visible,
gridview > child:focus:focus-visible,
iconview:focus:focus-visible,
columnview.view:focus:focus-visible,
treeview.view:focus:focus-visible,
notebook > header > tabs > arrow:focus:focus-visible,
notebook:focus:focus-visible > header > tabs > tab:checked {
  outline-color: @winome_focus_ring;
}

/* GNOME Shell controls that already draw an inset box-shadow focus ring must
   not also paint GTK4's outer outline on :focus-visible (prevents double rings
   and Default-theme blue outline bleed). */
.calendar .calendar-day:focus-visible,
.calendar .calendar-month-header .pager-button:focus-visible,
.datemenu-today-button:focus-visible,
.events-button:focus-visible,
.world-clocks-button:focus-visible,
.weather-button:focus-visible,
.message:focus-visible,
.message .message-header .message-close-button:focus-visible,
.message .message-header .message-expand-button:focus-visible,
.message-media-control:focus-visible,
.message-list-clear-button:focus-visible,
.overview-tile:focus-visible,
.page-navigation-arrow:focus-visible,
.page-indicator:focus-visible,
.modal-dialog-button:focus-visible,
.cancel-button:focus-visible,
.window-close:focus-visible,
.quick-slider .slider-bin:focus-visible {
  outline-style: none;
  outline-width: 0;
}

.popup-menu-item {
  color: #ffffff;
  background-image: none;
  border-image: none;
  border-style: none;
}
.popup-menu-item:focus:not(:focus-visible) {
  outline-style: none;
  outline-width: 0;
  box-shadow: none;
}

/* Page indicator dots follow upstream PageIndicators: inactive 2/3 scale & ~50%
   opacity, hover full opacity, active full scale & opacity, press 0.5 scale. */
.page-indicator,
.page-indicator:hover,
.page-indicator:active {
  background-color: transparent;
  box-shadow: none;
  padding: 6px 12px 0;
  min-width: 0;
  min-height: 0;
}
.page-indicator .page-indicator-icon {
  min-width: 10px;
  min-height: 10px;
  border-radius: 999px;
  background-color: #fafafb;
  opacity: 0.502;
  transform: scale(0.667);
  transition-property: opacity, transform;
  transition-duration: 300ms;
  transition-timing-function: cubic-bezier(0.25, 0.46, 0.45, 0.94);
}
.page-indicator:hover .page-indicator-icon {
  opacity: 1.0;
}
.page-indicator.active .page-indicator-icon,
.page-indicator.active:hover .page-indicator-icon {
  opacity: 1.0;
  transform: scale(1.0);
}
.page-indicator:active .page-indicator-icon {
  transform: scale(0.5);
}

/* Match GNOME St switch (.toggle-switch + .handle) on GTK4 GtkSwitch. */
switch.toggle-switch {
  min-width: 46px;
  min-height: 26px;
  padding: 0;
  border: none;
  box-shadow: none;
  background-image: none;
  border-radius: 999px;
}
switch.toggle-switch > slider {
  min-width: 20px;
  min-height: 20px;
  margin: 3px;
  padding: 0;
  border: none;
  border-radius: 999px;
  background-image: none;
  background-color: #d7d7d8;
  box-shadow: 0 2px 4px rgba(0, 0, 0, 0.2);
}
switch.toggle-switch:checked > slider {
  background-color: #ffffff;
}
switch.toggle-switch:focus:not(:focus-visible) {
  outline-style: none;
  outline-width: 0;
}

/* Match upstream StScrollBar thumb styling in scrollable shell surfaces. */
window.quick-settings-popover-window scrollbar,
window.winome-overview scrollbar {
  background-color: transparent;
  background-image: none;
  border: none;
}
window.quick-settings-popover-window scrollbar trough,
window.winome-overview scrollbar trough {
  background-color: transparent;
  background-image: none;
  border: none;
  margin: 0;
  padding: 2px;
}
window.quick-settings-popover-window scrollbar slider,
window.winome-overview scrollbar slider {
  min-width: 6px;
  min-height: 24px;
  border-radius: 8px;
  border: none;
  background-image: none;
  background-color: #727275;
}
window.quick-settings-popover-window scrollbar slider:hover,
window.winome-overview scrollbar slider:hover {
  background-color: #9b9b9d;
}
window.quick-settings-popover-window scrollbar slider:active,
window.winome-overview scrollbar slider:active {
  background-color: #868689;
}

/* Overview & AppFolder context GtkPopovers float cleanly without an arrow beak
   (GNOME 42+ BoxPointer) and re-assert 11pt Cantarell to override GTK4's
   built-in `popover.background { font: initial; }`. */
window.winome-overview popover.background > contents,
window#winomeAppFolderWindow popover.background > contents {
  background: transparent;
  background-color: transparent;
  border: none;
  box-shadow: none;
  padding: 0;
}
window.winome-overview popover.background > arrow,
window#winomeAppFolderWindow popover.background > arrow {
  background: transparent;
  background-color: transparent;
  border: none;
  box-shadow: none;
}
window.winome-overview popover.background.winome-context-popover,
window#winomeAppFolderWindow popover.background.winome-context-popover {
  background-color: transparent;
  font: 11pt "Cantarell";
}
window.winome-overview popover.background.winome-context-popover > contents,
window#winomeAppFolderWindow popover.background.winome-context-popover > contents {
  background-color: #36363a;
  color: #ffffff;
  font: 11pt "Cantarell";
  border-radius: 20px;
  border: 1px solid rgba(255, 255, 255, 0.09);
  box-shadow: 0 6px 18px 0 rgba(0, 0, 0, 0.45), 0 1px 4px 0 rgba(0, 0, 0, 0.28);
  padding: 6px;
  margin: 12px;
}

/* Floating HUD Action Bar for Overview window cards (Item 61: non-menu pill overlay). */
window.winome-overview popover.background.winome-window-hud {
  background-color: transparent;
  font: 11pt "Cantarell";
}
window.winome-overview popover.background.winome-window-hud > contents {
  background-color: rgba(34, 34, 38, 0.96);
  color: #ffffff;
  border-radius: 18px;
  border: 1px solid rgba(255, 255, 255, 0.14);
  box-shadow: 0 8px 24px 0 rgba(0, 0, 0, 0.52), 0 2px 6px 0 rgba(0, 0, 0, 0.30);
  padding: 12px 14px;
  margin: 14px;
}
.winome-window-hud-header {
  padding: 0 2px;
}
.winome-window-hud-title {
  color: rgba(255, 255, 255, 0.84);
  font-size: 0.91em;
  font-weight: 700;
}
.winome-window-hud-pill {
  background-color: rgba(255, 255, 255, 0.11);
  background-image: none;
  color: #ffffff;
  border: 1px solid rgba(255, 255, 255, 0.08);
  border-radius: 999px;
  padding: 6px 13px;
  min-height: 30px;
  box-shadow: none;
  font-weight: 600;
  font-size: 0.92em;
}
.winome-window-hud-pill:hover {
  background-color: rgba(255, 255, 255, 0.20);
  color: #ffffff;
}
.winome-window-hud-pill:active {
  background-color: rgba(255, 255, 255, 0.28);
}
.winome-window-hud-pill.destructive {
  background-color: rgba(224, 27, 36, 0.24);
  border-color: rgba(246, 97, 81, 0.35);
  color: #ff8e83;
}
.winome-window-hud-pill.destructive:hover {
  background-color: rgba(224, 27, 36, 0.42);
  color: #ffffff;
}
.winome-window-hud-sep {
  background-color: rgba(255, 255, 255, 0.10);
  min-height: 1px;
}
window.winome-overview popover.winome-context-popover button.popup-menu-item,
window.winome-overview popover.winome-context-popover button.popup-menu-item label,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item label {
  color: #ffffff;
  background-color: transparent;
  background-image: none;
  border: none;
  box-shadow: none;
  text-shadow: none;
  font-family: "Cantarell";
  font-size: 11pt;
  font-weight: 500;
}
window.winome-overview popover.winome-context-popover button.popup-menu-item,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item {
  border-radius: 10px;
  padding: 6px 12px;
  min-height: 28px;
}
window.winome-overview popover.winome-context-popover button.popup-menu-item:hover,
window.winome-overview popover.winome-context-popover button.popup-menu-item:focus-visible,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:hover,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:focus-visible {
  background-color: rgba(255, 255, 255, 0.12);
  color: #ffffff;
}
window.winome-overview popover.winome-context-popover button.popup-menu-item:hover label,
window.winome-overview popover.winome-context-popover button.popup-menu-item:focus-visible label,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:hover label,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:focus-visible label {
  color: #ffffff;
}
window.winome-overview popover.winome-context-popover button.popup-menu-item:active,
window.winome-overview popover.winome-context-popover button.popup-menu-item:active:hover,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:active,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:active:hover {
  background-color: rgba(255, 255, 255, 0.18);
  color: #ffffff;
}
window.winome-overview popover.winome-context-popover button.popup-menu-item:disabled,
window.winome-overview popover.winome-context-popover button.popup-menu-item:disabled label,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:disabled,
window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:disabled label {
  background-color: transparent;
  color: rgba(255, 255, 255, 0.45);
}

/* Floating notification toast toplevel keeps a transparent frame around cards
   with Cantarell typography and margin cushion so drop shadows do not clip. */
window#winomeToastWindow {
  background-color: transparent;
  box-shadow: none;
  font: 11pt "Cantarell";
}
window#winomeToastWindow .notification-banner {
  margin: 10px 16px 20px 16px;
  box-shadow: 0 6px 18px 0 rgba(0, 0, 0, 0.45), 0 1px 4px 0 rgba(0, 0, 0, 0.28);
}

/* Workspace switcher OSD toplevel (workspaceSwitcherPopup.js) stays completely
   transparent so only the GNOME dark capsule and workspace dots appear. */
window#winomeWsOsdWindow {
  background-color: transparent;
  background-image: none;
  box-shadow: none;
  border: none;
}

/* Action buttons rendered inside Windows toast cards & banners. */
.message .notification-actions {
  margin-top: 6px;
}
.message .notification-actions button.notification-button {
  min-height: 28px;
  padding: 4px 12px;
  border-radius: 999px;
  font-size: 0.91em;
  font-weight: 700;
  color: #ffffff;
  background-color: rgba(255, 255, 255, 0.12);
  border: none;
  box-shadow: none;
  background-image: none;
}
.message .notification-actions button.notification-button:hover {
  background-color: rgba(255, 255, 255, 0.2);
}
.message .notification-actions button.notification-button:active {
  background-color: rgba(255, 255, 255, 0.28);
}

/* Tray popover: clean GNOME 47/48 card with 4-column rounded icon tiles and
   minimalist animated chevron on the top bar. */
#panel .panel-button.tray-panel-button {
  padding: 0 9px;
}
#panel .panel-button.tray-panel-button .tray-chevron {
  transition-property: transform;
  transition-duration: 200ms;
  transition-timing-function: cubic-bezier(0.25, 0.46, 0.45, 0.94);
}
#panel .panel-button.tray-panel-button.open .tray-chevron {
  transform: rotate(180deg);
}
.quick-settings-popover-card.tray-popover-card {
  border-radius: 24px;
}
.tray-menu-box {
  padding: 16px;
}
.tray-menu-header {
  padding: 0 2px 2px 4px;
}
.tray-menu-title {
  font-weight: 700;
  font-size: 1.05em;
  color: #ffffff;
}
.tray-count-badge {
  background-color: rgba(255, 255, 255, 0.12);
  color: rgba(255, 255, 255, 0.85);
  border-radius: 999px;
  padding: 1px 8px;
  font-size: 0.82em;
  font-weight: 700;
}
.tray-header-button {
  background-image: none;
  border-image: none;
  border-style: none;
  border-radius: 999px;
  background-color: #48484b;
  color: #ffffff;
  padding: 5px 12px;
  min-height: 30px;
  transition-property: background-color, color;
  transition-duration: 120ms;
}
.tray-header-button.icon-button {
  padding: 0;
  min-width: 32px;
  min-height: 32px;
}
.tray-header-button:hover {
  background-color: #545459;
}
.tray-header-button:active {
  background-color: #626268;
}
.tray-header-button:focus:not(:focus-visible) {
  outline-style: none;
  outline-width: 0;
  box-shadow: none;
}
.tray-app-tile {
  background-image: none;
  border-image: none;
  border-style: none;
  outline: none;
  box-shadow: none;
  border-radius: 16px;
  padding: 8px 6px;
  background-color: rgba(255, 255, 255, 0.05);
  color: #ffffff;
  transition-property: background-color, color;
  transition-duration: 120ms;
}
.tray-app-tile:hover {
  background-color: rgba(255, 255, 255, 0.13);
  color: #ffffff;
}
.tray-app-tile:active {
  background-color: rgba(255, 255, 255, 0.21);
  color: #ffffff;
}
.tray-app-tile:focus:not(:focus-visible) {
  outline-style: none;
  outline-width: 0;
  box-shadow: none;
}
.tray-app-tile-label {
  font-size: 0.82em;
  font-weight: 500;
  color: rgba(255, 255, 255, 0.90);
}
.tray-empty-box {
  padding: 20px 12px;
}
.tray-empty-icon {
  color: rgba(255, 255, 255, 0.38);
}
.tray-empty-title {
  font-weight: 700;
  color: rgba(255, 255, 255, 0.55);
}
.tray-menu-hint {
  font-size: 0.80em;
  color: rgba(255, 255, 255, 0.45);
  padding-top: 2px;
}
separator.popup-separator-menu-item {
  background-color: rgba(255, 255, 255, 0.1);
  min-height: 1px;
  margin: 4px 2px;
}

/* App Menu non-interactive section headers (e.g. "Open Windows"). */
label.popup-menu-item.popup-inactive-menu-item:disabled {
  background-color: transparent;
  background-image: none;
  color: #b5b5b7;
  opacity: 1.0;
  font-size: 0.9em;
  font-weight: 700;
  padding: 4px 12px 2px 12px;
}

/* App Grid tiles & navigation arrows: forced highlight while AppMenu is open,
   crisp 5px running dot, drag-and-drop drop targets & edge hints, and circular
   hoverable page arrows matching upstream _app-grid.scss. */
.overview-tile.checked {
  color: #fafafb;
  background-color: #35353a;
}
.overview-tile.checked:hover {
  background-color: #46464c;
}
.overview-tile.dragging,
.overview-tile.app-folder.dragging {
  opacity: 0.0;
}
.overview-tile.drop-target,
.overview-tile.app-folder.drop-target,
.app-folder-dialog .overview-tile.drop-target {
  background-color: alpha(@winome_accent_color, 0.20);
  box-shadow: inset 0 0 0 2px alpha(@winome_accent_color, 0.80);
}
.app-grid-drag-ghost {
  border-radius: 0;
  padding: 0;
  background-color: transparent;
  box-shadow: none;
}
.app-grid-drop-indicator {
  min-width: 0;
  opacity: 0.0;
}
.app-grid-running-dot {
  min-width: 5px;
  min-height: 5px;
  margin-bottom: 0;
  transform: translateY(6px);
  border-radius: 999px;
  background-color: #fafafb;
}
.page-navigation-arrow {
  min-width: 24px;
  min-height: 24px;
  padding: 18px;
  margin: 6px;
  border-radius: 999px;
  transition-property: background-color, opacity;
  transition-duration: 150ms;
}
.page-navigation-hint {
  min-width: 56px;
  opacity: 0.0;
  transition-property: opacity, background-color;
  transition-duration: 180ms;
}
.page-navigation-hint.previous {
  background-image: linear-gradient(to right, rgba(255, 255, 255, 0.08), transparent);
  border-radius: 0 24px 24px 0;
}
.page-navigation-hint.next {
  background-image: linear-gradient(to left, rgba(255, 255, 255, 0.08), transparent);
  border-radius: 24px 0 0 24px;
}
.page-navigation-hint.dnd {
  opacity: 1.0;
  background-color: rgba(255, 255, 255, 0.07);
}
.page-navigation-hint.dnd.active-edge {
  background-color: alpha(@winome_accent_color, 0.24);
  box-shadow: inset 0 0 0 2px alpha(@winome_accent_color, 0.72);
}

/* Match upstream Message.expand()/unexpand() 180-degree chevron rotation. */
.message .message-header .message-expand-button image {
  transition-property: transform;
  transition-duration: 200ms;
  transition-timing-function: cubic-bezier(0.25, 0.46, 0.45, 0.94);
}
.message .message-header .message-expand-button.expanded image {
  transform: rotate(180deg);
}

/* Activities workspace dot transitions for multi-desktop state sync. */
#panel .panel-button#panelActivities .workspace-dot {
  transition-property: min-width, min-height, opacity, transform;
  transition-duration: 180ms;
  transition-timing-function: cubic-bezier(0.215, 0.61, 0.355, 1.0);
}
#panel .panel-button#panelActivities .workspace-dot.inactive {
  opacity: 0.5;
  transform: scale(0.75);
}

/* Floating modal & run dialogs keep a transparent frame around rounded .modal-dialog. */
window#winomeModalDialogWindow,
window#winomeRunDialogWindow,
window#winomeEndSessionLightbox {
  background-color: transparent;
  background-image: none;
  box-shadow: none;
  color: #ffffff;
  font: 11pt "Cantarell";
}
/* GNOME Shell ModalDialog radial-vignette lightbox (js/ui/lightbox.js:
   VIGNETTE_BRIGHTNESS = 0.5, VIGNETTE_SHARPNESS = 0.7 -> 0.50 center, 0.85 edge). */
.end-session-lightbox {
  background-image: radial-gradient(circle at center, rgba(0, 0, 0, 0.50) 0%, rgba(0, 0, 0, 0.85) 100%);
}
.modal-dialog {
  border: 1px solid rgba(255, 255, 255, 0.08);
  box-shadow: 0 12px 32px 0 rgba(0, 0, 0, 0.45);
  color: #ffffff;
}
.modal-dialog.end-session-dialog {
  min-width: 24em;
  padding: 24px;
}
.modal-dialog.end-session-dialog .modal-dialog-button {
  min-height: 0;
  outline-style: none;
  outline-width: 0;
}
.modal-dialog.run-dialog {
  min-width: 24em;
  padding: 24px;
}
.modal-dialog.run-dialog .modal-dialog-content-box {
  padding-top: 6px;
}
.modal-dialog.run-dialog entry.run-dialog-entry {
  background-image: none;
  border-image: none;
  border: none;
  outline-style: none;
  outline-width: 0;
  border-radius: 8px;
  padding: 12px 9px;
  min-height: 0;
  background-color: #48484c;
  color: #ffffff;
  caret-color: #ffffff;
  box-shadow: none;
}
.modal-dialog.run-dialog entry.run-dialog-entry:hover {
  background-color: #525256;
  color: #ffffff;
}
.modal-dialog.run-dialog entry.run-dialog-entry:focus,
.modal-dialog.run-dialog entry.run-dialog-entry:focus-within {
  background-color: #4b4d54;
  color: #ffffff;
  border: none;
  outline-style: none;
  outline-width: 0;
  box-shadow: inset 0 0 0 2px @winome_focus_ring;
}
.modal-dialog.run-dialog .run-dialog-description {
  color: #cccccc;
  font-size: 0.818em;
  font-weight: 400;
}
.modal-dialog.run-dialog .run-dialog-description.run-dialog-error-text {
  color: #ff7b72;
}
.modal-dialog.prompt-dialog {
  min-width: 28em;
  padding: 24px;
}
.modal-dialog.prompt-dialog .modal-dialog-content-box {
  padding-top: 12px;
}
.modal-dialog.prompt-dialog .modal-dialog-button-box {
  padding-top: 6px;
}
.modal-dialog.prompt-dialog .modal-dialog-button {
  min-height: 0;
  outline-style: none;
  outline-width: 0;
}
.modal-dialog.prompt-dialog .modal-dialog-button:disabled {
  color: rgba(255, 255, 255, 0.45);
  background-color: rgba(255, 255, 255, 0.07);
}
.prompt-dialog passwordentry.prompt-dialog-password-entry,
.prompt-dialog .prompt-dialog-password-entry {
  background-image: none;
  border-image: none;
  border: none;
  outline-style: none;
  outline-width: 0;
  border-radius: 8px;
  padding: 10px 12px;
  min-height: 0;
  background-color: #48484c;
  color: #ffffff;
  caret-color: #ffffff;
  box-shadow: none;
}
.prompt-dialog passwordentry.prompt-dialog-password-entry:hover,
.prompt-dialog .prompt-dialog-password-entry:hover {
  background-color: #525256;
  color: #ffffff;
}
.prompt-dialog passwordentry.prompt-dialog-password-entry:focus-within,
.prompt-dialog .prompt-dialog-password-entry:focus-within {
  background-color: #4b4d54;
  color: #ffffff;
  border: none;
  outline-style: none;
  outline-width: 0;
  box-shadow: inset 0 0 0 2px @winome_focus_ring;
}
.prompt-dialog passwordentry.prompt-dialog-password-entry text {
  background-color: transparent;
  background-image: none;
  border: none;
  box-shadow: none;
  outline-style: none;
  color: #ffffff;
  caret-color: #ffffff;
}
.prompt-dialog passwordentry.prompt-dialog-password-entry text placeholder {
  color: rgba(255, 255, 255, 0.58);
}
.prompt-dialog .prompt-dialog-password-entry image {
  -gtk-icon-size: 16px;
  padding: 0 4px;
  color: rgba(255, 255, 255, 0.78);
}
.prompt-dialog .prompt-dialog-password-entry image:hover {
  color: #ffffff;
}
.prompt-dialog .caps-lock-warning-label {
  color: #cd9309;
  font-size: 0.818em;
  font-weight: 400;
  padding-bottom: 4px;
}

/* Inline QuickToggleMenu sits cleanly in its own grid row (which already carries
   12px row spacing above and below); strip the %tile margin so edges align flush
   with the two-column grid. */
.quick-settings .quick-toggle-menu {
  margin: 0;
}

/* GNOME Background Apps collapsible footer toggle & rows (_quick-settings.scss). */
.quick-toggle.background-apps-quick-toggle,
.quick-toggle.background-apps-quick-toggle.button {
  min-height: 2.728em;
  color: #ffffff;
  background-color: transparent;
  background-image: none;
  border-style: none;
  box-shadow: none;
  padding: 6px 12px;
  border-radius: 999px;
}
.quick-toggle.background-apps-quick-toggle:hover,
.quick-toggle.background-apps-quick-toggle.button:hover {
  color: #ffffff;
  background-color: rgba(255, 255, 255, 0.08);
}
.quick-toggle.background-apps-quick-toggle:active,
.quick-toggle.background-apps-quick-toggle.button:active,
.quick-toggle.background-apps-quick-toggle.button:active:hover {
  color: #ffffff;
  background-color: rgba(255, 255, 255, 0.14);
}
.quick-toggle.background-apps-quick-toggle:focus,
.quick-toggle.background-apps-quick-toggle.button:focus {
  color: #ffffff;
}
.quick-toggle.background-apps-quick-toggle:focus:not(:focus-visible) {
  outline: none;
  box-shadow: none;
}
.quick-toggle.background-apps-quick-toggle label,
.quick-toggle.background-apps-quick-toggle image {
  color: #ffffff;
}
.background-apps-desc {
  font-size: 0.818em;
  color: rgba(255, 255, 255, 0.65);
  padding: 0 12px 8px 12px;
}
.background-app-item {
  padding: 8px 12px;
  border-radius: 12px;
  color: #ffffff;
}
.background-app-item .title {
  color: #ffffff;
}
.background-app-item .subtitle {
  color: rgba(255, 255, 255, 0.65);
}
.quick-toggle-menu .bg-app-action-btn {
  min-width: 28px;
  min-height: 28px;
  padding: 4px;
  border-radius: 999px;
  background-image: none;
  border-style: none;
  box-shadow: none;
  background-color: rgba(255, 255, 255, 0.13);
  color: #ffffff;
}
.quick-toggle-menu .bg-app-action-btn:hover {
  background-color: rgba(255, 255, 255, 0.22);
}
.quick-toggle-menu .bg-app-action-btn:active {
  background-color: rgba(255, 255, 255, 0.31);
}

/* Non-interactive calendar container and label widgets extend %card_flat or
   %flat_button; neutralize GTK4 pointer/focus pseudo-classes (including
   compound states like :active:hover that GTK4 propagates to ancestor
   GtkBox/GtkLabel widgets when clicking inside the calendar). */
.calendar:hover,
.calendar:active,
.calendar:active:hover,
.calendar:active:focus,
.calendar:focus,
.calendar:focus:hover,
.calendar:focus-visible,
.calendar:focus-within,
.calendar .calendar-month-header .calendar-month-label:hover,
.calendar .calendar-month-header .calendar-month-label:active,
.calendar .calendar-month-header .calendar-month-label:active:hover,
.calendar .calendar-month-header .calendar-month-label:active:focus,
.calendar .calendar-month-header .calendar-month-label:focus,
.calendar .calendar-month-header .calendar-month-label:focus:hover,
.calendar .calendar-month-header .calendar-month-label:focus-visible,
.calendar .calendar-month-header .calendar-month-label:selected,
.calendar .calendar-month-header .calendar-month-label:selected:hover,
.calendar .calendar-month-header .calendar-month-label:selected:focus,
.calendar .calendar-month-header .calendar-month-label:checked,
.calendar .calendar-month-header .calendar-month-label:checked:hover,
.calendar .calendar-month-header .calendar-month-label:checked:active,
.calendar .calendar-day-heading:hover,
.calendar .calendar-day-heading:active,
.calendar .calendar-day-heading:active:hover,
.calendar .calendar-day-heading:active:focus,
.calendar .calendar-day-heading:focus,
.calendar .calendar-day-heading:focus:hover,
.calendar .calendar-day-heading:focus-visible,
.calendar .calendar-day-heading:selected,
.calendar .calendar-day-heading:selected:hover,
.calendar .calendar-day-heading:selected:focus,
.calendar .calendar-day-heading:checked,
.calendar .calendar-day-heading:checked:hover,
.calendar .calendar-day-heading:checked:active {
  background-color: transparent;
  box-shadow: none;
  outline: none;
}

/* Upstream .message-list sets `border: solid ...; border-right-width: 1px;`
   intending only a vertical divider on the calendar-facing edge. */
.message-list {
  border-top-width: 0;
  border-bottom-width: 0;
  border-left-width: 0;
  border-right: 1px solid rgba(255, 255, 255, 0.08);
  margin-right: 4px;
  padding-right: 12px;
}
.message-list .message-list-placeholder,
.message-list .message-list-placeholder label,
.message-list .message-list-placeholder image {
  color: rgba(255, 255, 255, 0.42);
}
.message-list .message-list-placeholder label {
  font-size: 1.364em;
  font-weight: 700;
}
.message-list-controls {
  padding: 12px 6px 4px 6px;
}
.message-list-controls .message-list-clear-button {
  padding: 4px 20px;
  min-height: 30px;
  border-radius: 8px;
  background-color: #47474c;
}
.message-list-controls .message-list-clear-button:hover {
  background-color: #525258;
}
/* Upstream DateMenu calendar column precision (_calendar.scss). */
.datemenu-calendar-column {
  margin-left: 6px;
}
/* Today button: never paint a box/range highlight on rest, focus, or hover
   after switching dates/months — only brighten the text; paint the rounded
   range highlight strictly when pressed (:active) to jump back to Today. */
.datemenu-today-button,
.datemenu-today-button:hover,
.datemenu-today-button:focus,
.datemenu-today-button:focus:hover,
.datemenu-today-button:focus-visible,
.datemenu-today-button:focus-visible:hover {
  margin: 0;
  padding: 8px 9px;
  border-radius: 12px;
  background-color: transparent;
  background-image: none;
  border: none;
  box-shadow: none;
  outline: none;
}
.datemenu-today-button:active:not(.today-selected),
.datemenu-today-button:active:hover:not(.today-selected),
.datemenu-today-button:active:focus:not(.today-selected) {
  background-color: rgba(255, 255, 255, 0.14);
}
.datemenu-today-button.today-selected,
.datemenu-today-button.today-selected:hover,
.datemenu-today-button.today-selected:active,
.datemenu-today-button.today-selected:active:hover,
.datemenu-today-button.today-selected:active:focus,
.datemenu-today-button.today-selected:focus,
.datemenu-today-button.today-selected:focus:hover {
  background-color: transparent;
  box-shadow: none;
}
.datemenu-today-button .day-label {
  color: rgba(255, 255, 255, 0.90);
  font-weight: 600;
  font-size: 0.95em;
}
.datemenu-today-button.today-selected .day-label {
  color: rgba(255, 255, 255, 0.62);
  font-weight: 500;
}
.datemenu-today-button .date-label {
  font-size: 1.364em;
  font-weight: 800;
  color: #ffffff;
}
.datemenu-today-button.today-selected .date-label {
  color: #b8b8bc;
}
.calendar {
  margin: 0;
  padding: 0;
}
.calendar .calendar-month-header .calendar-month-label {
  background-color: transparent;
  color: #ffffff;
  font-weight: 700;
  padding: 8px 0;
}
.calendar .calendar-month-header .pager-button {
  border-radius: 999px;
  min-width: 36px;
  min-height: 36px;
  margin: 0 2px;
  padding: 0;
  background-color: transparent;
  color: #ffffff;
}
.calendar .calendar-month-header .pager-button:hover {
  background-color: #3e3e43;
}
.calendar .calendar-month-header .pager-button:active {
  background-color: #505056;
}
.calendar .calendar-day-heading {
  background-color: transparent;
  color: rgba(255, 255, 255, 0.55);
  font-size: 0.818em;
  font-weight: 600;
  margin: 4px 2px;
  padding: 3px 0;
}
.calendar .calendar-day {
  background-color: transparent;
  color: #ffffff;
  border-radius: 999px;
  min-width: 36px;
  min-height: 36px;
  margin: 2px;
  padding: 0;
  font-size: 0.818em;
  font-weight: 700;
}
.calendar .calendar-day.calendar-weekend {
  color: #9b9b9d;
}
.calendar .calendar-day.calendar-other-month,
.calendar .calendar-day.calendar-other-month.calendar-weekend {
  color: rgba(255, 255, 255, 0.38);
  font-weight: 400;
}
.calendar .calendar-day:hover {
  background-color: #3e3e43;
  color: #ffffff;
}
.calendar .calendar-day:active,
.calendar .calendar-day.selected,
.calendar .calendar-day:selected {
  background-color: rgba(255, 255, 255, 0.14);
  box-shadow: none;
  outline: none;
  color: #ffffff;
}
.calendar .calendar-day.selected:hover,
.calendar .calendar-day:selected:hover {
  background-color: rgba(255, 255, 255, 0.22);
  box-shadow: none;
  outline: none;
  color: #ffffff;
}
.calendar .calendar-day:focus-visible {
  box-shadow: inset 0 0 0 2px @winome_focus_ring;
  outline: none;
}
.calendar .calendar-day.calendar-today,
.calendar .calendar-day.calendar-today:selected,
.calendar .calendar-day.calendar-today.selected {
  background-color: #3584e4;
  box-shadow: none;
  color: #ffffff;
}
.calendar .calendar-day.calendar-today:hover,
.calendar .calendar-day.calendar-today:selected:hover {
  background-color: #468ee6;
  color: #ffffff;
}
.calendar .calendar-day.calendar-today:active {
  background-color: #5d9ce9;
  color: #ffffff;
}
.events-button,
.world-clocks-button {
  margin: 0;
  padding: 11px 12px;
  border-radius: 12px;
  background-color: #47474c;
}
.events-button:hover,
.world-clocks-button:hover {
  background-color: #515157;
}
.events-button .event-placeholder {
  font-style: italic;
  color: rgba(255, 255, 255, 0.55);
}

/* Floating AppFolderDialog toplevel sits cleanly above DWM miniature workspace
   thumbnails with per-pixel transparent rounded corners (matching upstream). */
window#winomeAppFolderWindow {
  background-color: transparent;
  box-shadow: none;
  font: 11pt "Cantarell";
}
.app-folder-dialog {
  min-width: 0;
  min-height: 0;
  border-radius: 64px;
  background-color: #38383b;
  color: #fafafb;
  box-shadow: inset 0 0 0 1px rgba(250, 250, 251, 0.1);
}
.app-folder-dialog .folder-name-container {
  padding: 24px 36px 0 36px;
}
.app-folder-dialog .folder-name-container .folder-name-label {
  font-weight: 800;
  font-size: 1.65em;
}
.app-folder-dialog .folder-name-container .folder-name-entry {
  min-width: 12em;
  min-height: 36px;
  padding: 4px 16px;
  border-radius: 999px;
  background-color: rgba(255, 255, 255, 0.12);
  color: #fafafb;
  font-weight: 800;
  font-size: 1.45em;
  border: none;
  outline: none;
  box-shadow: inset 0 0 0 2px @winome_focus_ring_strong;
}
.app-folder-dialog .folder-name-container .folder-name-entry > text {
  color: #fafafb;
  caret-color: #fafafb;
}
.app-folder-dialog .icon-button {
  border-radius: 999px;
  padding: 8px;
  min-width: 20px;
  min-height: 20px;
}
.app-folder-dialog .page-indicators {
  margin-bottom: 18px;
}
.app-folder-dialog .page-navigation-arrow {
  min-width: 20px;
  min-height: 20px;
  padding: 12px;
  margin: 4px;
  background-color: transparent;
  color: #fafafb;
}
.app-folder-dialog .page-navigation-arrow:hover {
  background-color: rgba(255, 255, 255, 0.10);
}
.app-folder-dialog .page-navigation-arrow:active {
  background-color: rgba(255, 255, 255, 0.16);
}
.app-folder-dialog .overview-tile {
  border-radius: 24px;
  padding: 12px;
}
#winome-folder-scrim {
  background-color: transparent;
}
.overview-tile.app-folder {
  color: #fafafb;
  background-color: #353539;
}
.overview-tile.app-folder:hover {
  color: #fafafb;
  background-color: #3e3e43;
}
.overview-tile.app-folder:active {
  color: #fafafb;
  background-color: #4b4b50;
}
.overview-tile.app-folder:active:hover {
  background-color: #54545a;
}
.overview-tile.app-folder:checked,
.overview-tile.app-folder.checked {
  color: #fafafb;
  background-color: #48484e;
}
.overview-tile.app-folder:checked:hover,
.overview-tile.app-folder.checked:hover {
  background-color: #515158;
}

/* Dedicated GNOME Search Results View (#searchResults / SearchResultsView). */
#searchResults,
#searchResultsContent {
  background-color: transparent;
}
.grid-search-result,
.list-search-result,
.search-provider-icon {
  background-image: none;
  border-image: none;
  border-style: none;
  outline: none;
  box-shadow: none;
}
.grid-search-result:focus:not(:focus-visible),
.list-search-result:focus:not(:focus-visible),
.search-provider-icon:focus:not(:focus-visible) {
  outline-style: none;
  outline-width: 0;
  box-shadow: none;
}
.overview-tile.selected,
.grid-search-result.selected,
.grid-search-result:checked {
  color: #fafafb;
  background-color: rgba(250, 250, 251, 0.14);
}
.overview-tile.selected:hover,
.grid-search-result.selected:hover,
.grid-search-result:checked:hover {
  background-color: rgba(250, 250, 251, 0.20);
}
.search-section-content {
  background-color: #38383b;
  color: #fafafb;
  border-radius: 24px;
  padding: 12px 16px;
  margin: 0 12px;
  box-shadow: inset 0 0 0 1px rgba(250, 250, 251, 0.06);
}
.list-search-result {
  padding: 8px 12px;
  border-radius: 13px;
  background-color: transparent;
  color: #fafafb;
}
.list-search-result:hover {
  background-color: rgba(250, 250, 251, 0.08);
}
.list-search-result:active {
  background-color: rgba(250, 250, 251, 0.16);
}
.list-search-result.selected,
.list-search-result:checked {
  color: #fafafb;
  background-color: rgba(250, 250, 251, 0.13);
}
.list-search-result.selected:hover,
.list-search-result:checked:hover {
  background-color: rgba(250, 250, 251, 0.18);
}
.list-search-result-title {
  font-weight: 600;
  color: #fafafb;
}
.list-search-result-description {
  color: #afafb1;
  font-size: 0.92em;
}
.search-provider-icon {
  padding: 8px 10px;
  border-radius: 13px;
  background-color: transparent;
  color: #fafafb;
}
.search-provider-icon:hover {
  background-color: rgba(250, 250, 251, 0.08);
  color: #fafafb;
}
.search-provider-icon:active {
  background-color: rgba(250, 250, 251, 0.16);
  color: #fafafb;
}
.search-provider-icon:disabled,
.search-provider-icon:disabled label,
.search-provider-icon:disabled image {
  background-color: transparent;
  color: #fafafb;
  opacity: 1.0;
}
.list-search-provider-details {
  font-weight: 700;
  color: #fafafb;
}
/* Upstream _search-results.scss: circular .system-action-icon tiles inside GridSearchResults. */
.system-action-icon {
  background-color: rgba(250, 250, 251, 0.10);
  color: #fafafb;
  border-radius: 999px;
  min-width: 72px;
  min-height: 72px;
}
.grid-search-result:hover .system-action-icon,
.grid-search-result.selected .system-action-icon {
  background-color: rgba(250, 250, 251, 0.16);
}
.search-statusbox {
  padding: 24px;
}
.search-statustext {
  font-size: 1.5em;
  font-weight: 700;
  color: rgba(250, 250, 251, 0.55);
}
"""

# em values in the stylesheet resolve against the St theme context font
# ("Sans 11" at 96dpi). GTK4 computes em the same way but CEILS the result,
# while GNOME's St engine rounds (x + 0.5), so a fractional value like
# 0.5455em (8.0006px) becomes 9px in GTK4 but 8px in GNOME. Re-assert the
# exact pixel values on the panel-critical rules so the two engines agree.
def _st_em():
    """1em in px as computed by st-theme-node.c (Sans 11, resolution 96)."""
    return 11.0 * (96.0 / 72.0)

def _st_round(value):
    return int(value + 0.5)

_PANEL_EM = _st_em()

# Panel height: #panel { height: 2.2em } -> 32px (not GTK4's 33px).
_PANEL_HEIGHT_PX = _st_round(2.2 * _PANEL_EM)
# Activities workspace dot: min-width/height 0.5455em -> 8px (not 9px).
_DOT_SIZE_PX = _st_round(0.5455 * _PANEL_EM)
# Activities indicators-box padding: 0 0.2045em -> 3px (not 4px).
_ACTIVITIES_PAD_PX = _st_round(0.2045 * _PANEL_EM)

PANEL_PX_OVERRIDE = """
/* Re-assert exact px values where GTK4's em ceiling differs from St rounding. */
#panel {
  min-height: %(panel_height)spx;
}
#panel .panel-button#panelActivities box {
  padding-left: %(activities_pad)spx;
  padding-right: %(activities_pad)spx;
}
#panel .panel-button#panelActivities .workspace-dot {
  min-width: %(dot_size)spx;
  min-height: %(dot_size)spx;
}
""" % {
    'panel_height': _PANEL_HEIGHT_PX,
    'activities_pad': _ACTIVITIES_PAD_PX,
    'dot_size': _DOT_SIZE_PX,
}


# St state/language pseudo-classes with no GTK4 equivalent. Rules containing
# only these are dropped (they describe St-specific states the shell does not
# use). A selector group may mix mapped and unmapped pseudo-classes on one line;
# individual comma-separated sub-selectors are filtered below.
UNKNOWN_PSEUDO_CLASSES = set([
    ':overview', ':rtl', ':highlighted', ':logged-in', ':latched',
    ':cast', ':second-in-stack', ':primary-monitor', ':lower-in-stack',
    ':drop',
])


def _clean_subselector(sub):
    """Map one comma-separated sub-selector, or return None to drop it."""
    for cls in UNKNOWN_PSEUDO_CLASSES:
        if cls in sub:
            return None
    # Standalone ' :ltr' targets arbitrary LTR descendants; drop it so we do
    # not mistakenly apply child offsets to the parent selector.
    if re.search(r'(?<!\S):ltr\b', sub):
        return None

    out = re.sub(r'(?<=\S):ltr\b', '', sub)
    for st_cls, gtk_cls in PSEUDO_CLASS_MAP.items():
        out = out.replace(st_cls, gtk_cls)

    # The panel buttons share the highlight between :hover and :focus in GNOME.
    # GTK4, unlike gnome-shell, gives the first focusable panel button keyboard
    # focus when the window is shown (FOCUSED, but not FOCUS_VISIBLE), which
    # would leave a permanent fill. :focus-visible matches GTK4's keyboard-only
    # focus (Tab), so the panel only highlights on real keyboard focus.
    if '#panel' in out:
        out = re.sub(r':focus(?!-visible)', ':focus-visible', out)

    return map_element_selectors(out)


def process_selector(selector):
    """Map St pseudo-classes to GTK4 names.

    Returns (kind, text) where kind is 'keep' or 'drop'.
    """
    if '{' in selector:
        head, _, tail = selector.partition('{')
        indent = head[:len(head) - len(head.lstrip())]
        kept = []
        for part in head.split(','):
            cleaned = _clean_subselector(part)
            if cleaned is not None and cleaned.strip():
                kept.append(cleaned.strip())
        if not kept:
            return ('drop', None)
        return ('keep', f"{indent}{', '.join(kept)} {{{tail}")

    stripped = selector.rstrip()
    has_comma = stripped.endswith(',')
    body = stripped[:-1] if has_comma else stripped
    indent = body[:len(body) - len(body.lstrip())]
    kept = []
    for part in body.split(','):
        cleaned = _clean_subselector(part)
        if cleaned is not None and cleaned.strip():
            kept.append(cleaned.strip())
    if not kept:
        return ('drop', None)
    suffix = ',' if has_comma else ''
    return ('keep', f"{indent}{', '.join(kept)}{suffix}")


def process_declaration(prop, value):
    """Return a list of (prop, value) tuples, or None to drop the decl."""
    prop = prop.strip()
    value = value.strip()

    # GTK4 does not support !important on some properties (e.g. box-shadow);
    # strip it globally as we have no specificity conflicts.
    value = value.replace('!important', '').strip()

    # GTK4 sizing properties reject 'auto'; in St it means "no constraint",
    # so drop such declarations entirely.
    if value == 'auto':
        return None

    # GNOME uses "box-shadow: inset 0 0 0 100px <color>" as a background fill
    # hack (see _drawing.scss panel_button_fill). GTK4 renders this huge spread
    # unreliably (state sticks after hover/click), so translate it into a
    # background-color fill, which is visually equivalent for panel buttons.
    if prop == 'box-shadow':
        m = re.match(r'^inset 0 0 0 100px (.+)$', value)
        if m:
            return [('background-color', m.group(1))]
        # Keep GNOME focus/drop rings dynamic via @winome_focus_ring* tokens
        # instead of baking ACCENT_COLOR (#3584e4) at build time.
        if '-st-accent-color' in value:
            v = value
            v = v.replace(
                'st-transparentize(st-mix(-st-accent-color, #ffffff, 60%), 0.2)',
                '@winome_focus_ring')
            v = v.replace(
                'st-transparentize(st-lighten(-st-accent-color, 30%), 0.2)',
                '@winome_focus_ring')
            v = v.replace(
                'st-transparentize(-st-accent-color, 0.2)',
                '@winome_focus_ring_strong')
            v = v.replace(
                'st-transparentize(-st-accent-color, 0.65)',
                '@winome_focus_ring_subtle')
            v = v.replace(
                'st-lighten(-st-accent-color, 20%)',
                '@winome_focus_ring')
            if v != value:
                return [('box-shadow', v)]

    if prop in ('border', 'border-color') and '-st-accent-color' in value:
        if 'st-' not in value.replace('-st-accent-color', ''):
            return [(prop, value.replace('-st-accent-color',
                                         '@winome_accent_color'))]

    if prop == 'icon-shadow':
        return [('filter', f'drop-shadow({eval_color_value(value)})')]

    if prop == 'background-image':
        value = value.replace(
            'resource:///org/gnome/shell/theme/calendar-today.svg',
            'resource:///org/winome/theme/calendar-today.svg',
        ).replace(
            'resource:///org/gnome/shell/theme/workspace-placeholder.svg',
            'resource:///org/winome/theme/workspace-placeholder.svg',
        )

    if prop in DROP:
        return None
    if prop in RENAME:
        return [(RENAME[prop], eval_color_value(value))]
    if prop in EXPAND:
        return [(p, eval_color_value(value)) for p in EXPAND[prop]]
    return [(prop, eval_color_value(value))]


# St's `transition-property` defaults to `background-color` when a rule only
# sets `transition-duration`, so GNOME animates hover fills with the bare
# `transition-duration: 100ms` seen all over _common.scss (%menuitem,
# %card_common). GTK4 has no such default and silently ignores the declaration,
# which is why ported hover states snap instead of fading.
#
# The properties below are what GNOME's button/card mixins actually transition;
# supplying them restores the timing without changing any colour or duration.
TRANSITION_PROPERTY_DEFAULT = 'background-color, color, border-color, box-shadow'


def inject_transition_property(css):
    """Add the implicit transition-property to blocks that only set a duration.

    Purely textual and block-local: walks each {...} body, and when it finds a
    `transition-duration` with no `transition-property` (and no `transition`
    shorthand that already carries one), inserts the default list immediately
    before the duration so the declarations keep St's reading order.
    """
    lines = css.split('\n')
    out = []
    block_start = None   # index in `out` of the line holding the opening '{'
    depth = 0
    has_duration = False
    has_property = False

    def close_block():
        """Insert the default property list into the finished body, if needed.

        Looks back from the end of `out` for the transition-duration line. The
        caller must have appended the block's final line already: when the block
        closes on its last declaration ("transition-duration: 400ms; }"), that
        line is both the duration and the closer.
        """
        nonlocal has_duration, has_property
        if not (has_duration and not has_property):
            return
        for i in range(len(out) - 1, block_start, -1):
            m = re.match(r'^(\s*)transition-duration\s*:', out[i])
            if m:
                out.insert(i, '%stransition-property: %s;' % (
                    m.group(1), TRANSITION_PROPERTY_DEFAULT))
                break
        has_duration = False
        has_property = False

    for line in lines:
        stripped = line.strip()

        # A body we are collecting: only its declarations matter.
        if block_start is not None:
            if re.match(r'^\s*transition-duration\s*:', line):
                has_duration = True
            elif re.match(r'^\s*(transition-property|transition)\s*:', line):
                has_property = True

            # The body may close on its own line or ride on the last
            # declaration ("padding: 9px 12px; }"). Append first so the closer
            # is part of the block when close_block() searches for the
            # duration line.
            closes = (stripped == '}'
                      or (stripped.endswith('}') and '{' not in stripped
                          and stripped != ''))
            out.append(line)
            if closes:
                close_block()
                block_start = None
                depth = 0
            continue
            continue

        out.append(line)
        if stripped.endswith('{'):
            block_start = len(out) - 1
            depth = line.count('{') - line.count('}')
            has_duration = False
            has_property = False

    return '\n'.join(out)


def main():
    if len(sys.argv) < 3:
        print('usage: convert-st-css.py <in.css> <out.css>')
        sys.exit(1)

    with open(sys.argv[1], 'r', encoding='utf-8') as f:
        css = f.read()

    out_lines = []
    # Number of open braces we are currently skipping (dropped rule block).
    drop_depth = 0

    for line in css.split('\n'):
        stripped = line.strip()

        # If skipping a dropped block, still track brace depth so we know
        # when the block ends.
        if drop_depth > 0:
            drop_depth += stripped.count('{') - stripped.count('}')
            continue

        # Declaration line?
        m = re.match(r'^(\s*)([a-zA-Z-]+)\s*:\s*([^;]+);(\s*)(\}?)\s*$', line)
        if m:
            indent = m.group(1)
            prop = m.group(2)
            value = m.group(3)
            trailing = m.group(5)
            result = process_declaration(prop, value)
            if result is None:
                if trailing:
                    out_lines.append('%s}' % indent)
                continue
            for p, v in result:
                out_lines.append('%s%s: %s;%s' % (indent, p, v, trailing))
            continue

        # Selector / structural line: check for unknown pseudo-classes.
        if '{' in stripped or ':' in line:
            kind, text = process_selector(line)
            if kind == 'drop':
                if ('{' in line and out_lines
                        and out_lines[-1].rstrip().endswith(',')):
                    brace_idx = line.index('{')
                    prev = re.sub(r',\s*$', '', out_lines.pop().rstrip())
                    text = f'{prev} {line[brace_idx:].lstrip()}'
                else:
                    # Drop this rule block entirely. Count the '{' (if any) and
                    # its matching '}'.
                    drop_depth = line.count('{') - line.count('}')
                    continue
            out_lines.append(text)
        elif stripped.endswith(',') and re.search(r'\bSt[A-Za-z]', line):
            # Continuation line of a multi-line selector group. The { line is
            # processed above; only map St element names here (pseudo-class
            # handling must not drop a single line of the group).
            out_lines.append(map_element_selectors(line))
        else:
            out_lines.append(line)

    out = '\n'.join(out_lines)
    out = re.sub(r'\n\s*\n\s*\n', '\n\n', out)

    # GTK4's GtkButton has an Adwaita default gradient background
    # (background-image) that is NOT disabled by GNOME's background-color:
    # transparent. Without this override, the button's default gradient stacks
    # with the GNOME box-shadow hover highlight, producing a double highlight.
    out += GTK4_BUTTON_OVERRIDE
    out += PANEL_PX_OVERRIDE

    out = inject_transition_property(out)

    with open(sys.argv[2], 'w', encoding='utf-8') as f:
        f.write('/* SPDX-License-Identifier: GPL-2.0-only */\n')
        f.write('/* Converted for GTK4 from gnome-shell-dark.css. */\n')
        f.write('/* Dynamic accent & focus-ring tokens (overridden at runtime by\n')
        f.write('   g_dynamic_theme_provider when following Windows accent). */\n')
        f.write('@define-color winome_accent_color #3584e4;\n')
        f.write('@define-color winome_focus_ring rgba(134, 181, 239, 0.800);\n')
        f.write('@define-color winome_focus_ring_strong rgba(53, 132, 228, 0.850);\n')
        f.write('@define-color winome_focus_ring_subtle rgba(53, 132, 228, 0.350);\n\n')
        f.write(out)

    print('Wrote %s' % sys.argv[2])


if __name__ == '__main__':
    main()
