#!/usr/bin/env python3
"""Generate C++ headers for AC2's in-game settings panel from Affogato's
settings.json catalog and the OFL Orbitron/Rajdhani TTF fonts.

Stdlib only, invoked at CMake build time by games/ac2/port/CMakeLists.txt.
"""

from __future__ import annotations

import argparse
import json
import os


def c_str(s: str) -> str:
    out = ['"']
    for ch in s:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif ord(ch) < 32 or ord(ch) >= 127:
            for b in ch.encode("utf-8"):
                out.append(f"\\x{b:02x}")
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


def write_if_changed(path: str, content: str) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as f:
            if f.read() == content:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)


def platform_mask(platforms: list[str] | None) -> str:
    if not platforms:
        return "kPlatAll"
    parts = []
    for p in platforms:
        if p == "linux":
            parts.append("kPlatLinux")
        elif p == "windows":
            parts.append("kPlatWindows")
    return " | ".join(parts) if parts else "kPlatAll"


def gen_catalog(catalog_path: str) -> str:
    with open(catalog_path, "r", encoding="utf-8") as f:
        data = json.load(f)

    kind_map = {
        "choice": "SettingKind::kChoice",
        "slider": "SettingKind::kSlider",
        "key": "SettingKind::kKey",
        "path": "SettingKind::kPath",
    }

    lines = [
        "// Generated from launcher/settings.json by gen_settings_assets.py. Do not edit.",
        "",
    ]

    tab_entries = []
    for ti, tab in enumerate(data.get("tabs", [])):
        tab_id = tab["id"]
        tab_title = tab["title"]
        rows = tab.get("rows", [])
        row_inits = []
        for ri, row in enumerate(rows):
            kind = row.get("kind", "choice")
            if kind not in kind_map:
                raise ValueError(f"Unknown setting kind: {kind!r} in row {row.get('key')!r}")
            values = row.get("values") or []
            labels = row.get("labels") or values
            val_sym = "nullptr"
            lbl_sym = "nullptr"
            if values:
                val_sym = f"kTab{ti}Row{ri}Values"
                lbl_sym = f"kTab{ti}Row{ri}Labels"
                lines.append(
                    f"static const char* const {val_sym}[] = {{"
                    + ", ".join(c_str(str(v)) for v in values)
                    + "};"
                )
                lines.append(
                    f"static const char* const {lbl_sym}[] = {{"
                    + ", ".join(c_str(str(v)) for v in labels)
                    + "};"
                )
            row_inits.append(
                "    {"
                + ", ".join([
                    c_str(str(row["key"])),
                    c_str(str(row["label"])),
                    kind_map[kind],
                    val_sym,
                    lbl_sym,
                    str(len(values)),
                    str(int(row.get("min", 0))),
                    str(int(row.get("max", 0))),
                    str(int(row.get("step", 1))),
                    c_str(str(row.get("unit", ""))),
                    c_str(str(row.get("default", ""))),
                    c_str(str(row.get("help", ""))),
                    c_str(str(row.get("screen", ""))),
                    platform_mask(row.get("platforms")),
                ])
                + "},"
            )
        rows_sym = f"kTab{ti}Rows"
        lines.append(f"static const CatalogRow {rows_sym}[] = {{")
        lines.extend(row_inits)
        lines.append("};")
        tab_entries.append(f"    {{{c_str(tab_id)}, {c_str(tab_title)}, {rows_sym}, {len(rows)}}},")

    lines.append("static const CatalogTab kCatalogTabs[] = {")
    lines.extend(tab_entries)
    lines.append("};")
    lines.append(f"static constexpr int kCatalogTabCount = {len(tab_entries)};")
    lines.append("")
    return "\n".join(lines)


def gen_fonts(fonts_dir: str) -> str:
    specs = [
        ("orbitron-700.ttf", "kFontOrbitron700"),
        ("orbitron-900.ttf", "kFontOrbitron900"),
        ("rajdhani-600.ttf", "kFontRajdhani600"),
        ("rajdhani-700.ttf", "kFontRajdhani700"),
    ]
    lines = [
        "// Generated from games/ac2/port/fonts/*.ttf (SIL OFL 1.1) by gen_settings_assets.py. Do not edit.",
        "",
    ]
    for filename, symbol in specs:
        path = os.path.join(fonts_dir, filename)
        with open(path, "rb") as f:
            blob = f.read()
        lines.append(f"static constexpr unsigned char {symbol}[] = {{")
        for i in range(0, len(blob), 20):
            chunk = blob[i : i + 20]
            lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
        lines.append("};")
        lines.append(f"static constexpr int {symbol}Size = {len(blob)};")
        lines.append("")
    return "\n".join(lines)


def gen_phobos_fonts(fonts_dir: str) -> str:
    specs = [
        ("phobos-ui.ttf", "kFontPhobosUi"),
        ("phobos-display.ttf", "kFontPhobosDisplay"),
        ("phobos-hud.ttf", "kFontPhobosHud"),
        ("phobos-wide.ttf", "kFontPhobosWide"),
    ]
    lines = [
        "// Generated from games/ac2/port/fonts/phobos/*.ttf (MIT) by gen_settings_assets.py. Do not edit.",
        "",
    ]
    for filename, symbol in specs:
        path = os.path.join(fonts_dir, filename)
        with open(path, "rb") as f:
            blob = f.read()
        lines.append(f"static constexpr unsigned char {symbol}[] = {{")
        for i in range(0, len(blob), 20):
            chunk = blob[i : i + 20]
            lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
        lines.append("};")
        lines.append(f"static constexpr int {symbol}Size = {len(blob)};")
        lines.append("")
    return "\n".join(lines)


def gen_art(icon_path: str, patch_path: str) -> str:
    specs = [
        (icon_path, "kArtIconPng"),
        (patch_path, "kArtPatchPng"),
    ]
    lines = [
        "// Generated from Phobos brand PNG assets by gen_settings_assets.py. Do not edit.",
        "",
    ]
    for path, symbol in specs:
        with open(path, "rb") as f:
            blob = f.read()
        lines.append(f"static constexpr unsigned char {symbol}[] = {{")
        for i in range(0, len(blob), 20):
            chunk = blob[i : i + 20]
            lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
        lines.append("};")
        lines.append(f"static constexpr int {symbol}Size = {len(blob)};")
        lines.append("")
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate AC2 settings panel and launcher C++ headers.")
    parser.add_argument("--catalog", required=True, help="Path to launcher/settings.json")
    parser.add_argument("--fonts", required=True, help="Directory with Orbitron/Rajdhani TTF files")
    parser.add_argument("--out-catalog", required=True, help="Output path for settings_catalog.inc")
    parser.add_argument("--out-fonts", required=True, help="Output path for settings_fonts.inc")
    parser.add_argument("--phobos-fonts", default=None, help="Directory with Phobos Type TTF files")
    parser.add_argument("--out-phobos-fonts", default=None, help="Output path for phobos_fonts.inc")
    parser.add_argument("--art-icon", default=None, help="Path to assets/icon.png")
    parser.add_argument("--art-patch", default=None, help="Path to docs/brand/logo/phobos-mark-1024.png")
    parser.add_argument("--out-art", default=None, help="Output path for launcher_art.inc")
    args = parser.parse_args()

    write_if_changed(args.out_catalog, gen_catalog(args.catalog))
    write_if_changed(args.out_fonts, gen_fonts(args.fonts))
    if args.phobos_fonts and args.out_phobos_fonts:
        write_if_changed(args.out_phobos_fonts, gen_phobos_fonts(args.phobos_fonts))
    if args.out_art and args.art_icon and args.art_patch:
        write_if_changed(args.out_art, gen_art(args.art_icon, args.art_patch))


if __name__ == "__main__":
    main()
