#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from output import write_if_changed
from sexp import Sym, plist, read_file

PALETTE_KEYS = (
    "window",
    "base",
    "alternate-base",
    "button",
    "text",
    "disabled-text",
    "light",
    "midlight",
    "mid",
    "dark",
    "shadow",
    "highlight",
    "highlighted-text",
    "link",
    "link-visited",
)
THEME_KEYS = {
    "name",
    "palette",
    "dark",
    "high-contrast",
    "gpu-fast-color",
    "gpu-accurate-color",
    "gpu-accurate-text-color",
    "focus-color",
    "muted-color",
    "success-color",
    "accent-hover-color",
    "accent-pressed-color",
    "library-selected-color",
}
THEME_COLORS = (
    "gpu-fast-color",
    "gpu-accurate-color",
    "gpu-accurate-text-color",
    "focus-color",
    "muted-color",
    "success-color",
    "accent-hover-color",
    "accent-pressed-color",
    "library-selected-color",
)
NO_COLOR = 0xFFFFFFFF
HOTKEY_KEYS = {"group", "keys", "controller", "context", "repeat"}
CONTEXTS = {"WindowShortcut", "WidgetWithChildrenShortcut", "WidgetShortcut",
            "ApplicationShortcut"}


def cxx_string(text):
    if not isinstance(text, str):
        raise ValueError(f"expected a string, got {text!r}")
    escaped = text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
    return f'"{escaped}"'


def flag(options, key):
    value = options.get(key, Sym("nil"))
    if value not in (Sym("t"), Sym("nil")):
        raise ValueError(f":{key} must be t or nil, not {value!r}")
    return "true" if value == Sym("t") else "false"


def color(options, key):
    if key not in options:
        return NO_COLOR
    value = options[key]
    if isinstance(value, bool) or not isinstance(value, int) or not 0 <= value <= 0xFFFFFF:
        raise ValueError(f":{key} must be a 24-bit color, not {value!r}")
    return value


def checked(form, keys):
    if len(form) < 2 or not isinstance(form[1], str):
        raise ValueError(f"{form[0]} needs a string name")
    options, rest = plist(form[2:])
    unknown = set(options) - keys
    if rest or unknown:
        raise ValueError(f"{form[0]} {form[1]}: unknown or malformed options "
                         f"{sorted(unknown) or rest}")
    return options


def palette(form):
    options = checked(form, set(PALETTE_KEYS))
    missing = [key for key in PALETTE_KEYS if key not in options]
    if missing:
        raise ValueError(f"defpalette {form[1]}: missing {missing}")
    return {key: color(options, key) for key in PALETTE_KEYS}


def theme(form, palettes):
    options = checked(form, THEME_KEYS)
    for key in ("name", "palette"):
        if key not in options:
            raise ValueError(f"deftheme {form[1]}: missing :{key}")
    name = options["name"]
    palette_name = options["palette"]
    if not isinstance(name, str) or not isinstance(palette_name, str):
        raise ValueError(f"deftheme {form[1]}: :name and :palette must be strings")
    if palette_name not in palettes:
        raise ValueError(f"deftheme {form[1]}: unknown palette {palette_name!r}")
    palette_fields = ", ".join(f"0x{palettes[palette_name][key]:06x}"
                               for key in PALETTE_KEYS)
    fields = [
        f'QT_TRANSLATE_NOOP("ConfigureUi", {cxx_string(name)})',
        cxx_string(form[1]),
        "{" + palette_fields + "}",
        flag(options, "dark"),
        flag(options, "high-contrast"),
        *(f"0x{color(options, key):08x}" for key in THEME_COLORS),
    ]
    return "    {" + ", ".join(fields) + "},"


def hotkey(form):
    options = checked(form, HOTKEY_KEYS)
    context = options.get("context", "WindowShortcut")
    if context not in CONTEXTS:
        raise ValueError(f"defhotkey {form[1]}: unknown context {context}")
    group = options.get("group", "Main Window")
    return (
        f'    {{std::string{{QT_TRANSLATE_NOOP("Hotkeys", {cxx_string(form[1])})}}, '
        f'std::string{{QT_TRANSLATE_NOOP("Hotkeys", {cxx_string(group)})}}, '
        f'{{std::string{{{cxx_string(options.get("keys", ""))}}}, '
        f'std::string{{{cxx_string(options.get("controller", ""))}}}, Qt::{context}, '
        f"{flag(options, 'repeat')}}}}},"
    )


def generate(source):
    forms = read_file(source)
    known = {"defpalette", "deftheme", "defhotkey"}
    for form in forms:
        if form[0] not in known:
            raise ValueError(f"unknown form {form[0]}")
    palettes = {}
    for form in forms:
        if form[0] == "defpalette":
            if form[1] in palettes:
                raise ValueError(f"duplicate defpalette {form[1]}")
            palettes[form[1]] = palette(form)
    themes = [theme(form, palettes) for form in forms if form[0] == "deftheme"]
    hotkeys = [hotkey(form) for form in forms if form[0] == "defhotkey"]
    lines = [
        f"// Generated by tools/codegen/qt_tables.py from {Path(source).name}. Do not edit.",
        f"inline const std::array<Theme, {len(themes)}> themes{{{{",
        *themes,
        "}};",
        f"inline const std::array<Shortcut, {len(hotkeys)}> default_hotkeys{{{{",
        *hotkeys,
        "}};",
    ]
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    write_if_changed(args.output, generate(args.source))


if __name__ == "__main__":
    main()
