#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: Apache-2.0
"""Generate assets/builtin_subset.ttf (OFL-1.1 subset of ChillDuanSansVF covering UI + GB2312 Level-1)."""

from __future__ import annotations

import argparse
import re
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "assets" / "builtin_subset.ttf"
MAX_BYTES = 1400 * 1024
STRING_RE = re.compile(r'"(?:\\.|[^"\\])*"')

EXTRA_PUNCT_AND_SYMBOLS = (
    "　、，。．！？；：（）［］｛｝〈〉《》「」『』【】〔〕“”‘’"
    "％‰—…·•▲▼◀▶●○■□✓✕↩⟳★☆⚡🪫📶🔌📚🔤📖✂️⚙️🏠📑🎓🛡️⚠️"
    "←↑→↓↔↕°℃±×÷≈≠≤≥①②③④⑤⑥⑦⑧⑨⑩ⅠⅡⅢⅣⅤⅥⅦⅧⅨⅩ"
    "āáǎàēéěèīíǐìōóǒòūúǔùǖǘǚǜ"
)


def ascii_printable() -> str:
    return "".join(chr(i) for i in range(0x20, 0x7F))


def gb2312_level1_chars() -> str:
    """Return all 3,755 GB2312 Level-1 everyday Simplified Chinese characters + GB2312 symbols."""
    chars: list[str] = []
    # GB2312 Areas 1..9 (punctuation, digits, kana, Greek, Cyrillic, Pinyin) + Areas 16..55 (3755 Level-1 Hanzi)
    areas = list(range(1, 10)) + list(range(16, 56))
    for area in areas:
        lead = 0xA0 + area
        for pos in range(1, 95):
            trail = 0xA0 + pos
            try:
                chars.append(bytes([lead, trail]).decode("gb2312"))
            except UnicodeDecodeError:
                pass
    return "".join(chars)


def scan_project_strings() -> str:
    parts: list[str] = []
    for folder in (
        ROOT / "components" / "picopure_core",
        ROOT / "components" / "board_hal",
        ROOT / "boards",
        ROOT / "main",
        ROOT / "host_sim",
        ROOT / "tools" / "build_dict.py",
        ROOT / "tools" / "gen_welcome_epub.py",
    ):
        if folder.is_file():
            files = [folder]
        elif folder.is_dir():
            files = list(folder.rglob("*.c")) + list(folder.rglob("*.h")) + list(folder.rglob("*.py"))
        else:
            continue
        for fp in files:
            text = fp.read_text(encoding="utf-8", errors="ignore")
            for m in STRING_RE.finditer(text):
                parts.append(m.group(0)[1:-1])
    epub = ROOT / "assets" / "welcome_guide.epub"
    if epub.is_file():
        with zipfile.ZipFile(epub, "r") as zf:
            for name in zf.namelist():
                if name.endswith((".xhtml", ".opf", ".ncx")):
                    parts.append(zf.read(name).decode("utf-8", errors="ignore"))
    return "".join(parts)


def unique_sorted(*chunks: str) -> str:
    seen: set[str] = set()
    out: list[str] = []
    for chunk in chunks:
        for ch in chunk:
            if ch in seen or ord(ch) < 0x20:
                continue
            seen.add(ch)
            out.append(ch)
    return "".join(sorted(out, key=ord))


def rename_subset(font) -> None:
    names = {
        1: "PicoPure Builtin UI",
        3: "PicoPure Builtin UI 1.0",
        4: "PicoPure Builtin UI",
        6: "PicoPureBuiltinUI",
        16: "PicoPure Builtin UI",
        18: "PicoPure Builtin UI",
        21: "PicoPure Builtin UI",
        25: "PicoPureBuiltinUI",
    }
    for rec in list(font["name"].names):
        if rec.nameID in names:
            font["name"].setName(names[rec.nameID], rec.nameID, rec.platformID, rec.platEncID, rec.langID)


def build_subset(src: Path, text: str, dest: Path) -> int:
    from fontTools.subset import Options, Subsetter
    from fontTools.ttLib import TTFont
    from fontTools.varLib.instancer import instantiateVariableFont

    vf = TTFont(src)
    if "fvar" in vf:
        inst = instantiateVariableFont(vf, {"wght": 420}, inplace=False)
        vf.close()
        vf = inst
    opts = Options()
    opts.layout_features = []
    opts.notdef_outline = True
    opts.recommended_glyphs = True
    opts.ignore_missing_glyphs = True
    opts.glyph_names = False
    subsetter = Subsetter(options=opts)
    subsetter.populate(text=text)
    subsetter.subset(vf)
    for table in vf["cmap"].tables:
        if table.isUnicode() and ord("-") in table.cmap and 0x2013 not in table.cmap:
            table.cmap[0x2013] = table.cmap[ord("-")]
    rename_subset(vf)
    dest.parent.mkdir(parents=True, exist_ok=True)
    vf.save(dest)
    vf.close()
    return dest.stat().st_size


def find_source_font() -> Path:
    for candidate in (
        ROOT / "sdcard" / "fonts" / "ChillDuanSansVF.ttf",
        ROOT / "ChillDuanSansVF.ttf",
        ROOT / "tools" / "fonts" / "ChillDuanSansVF.ttf",
    ):
        if candidate.is_file():
            return candidate
    return ROOT / "sdcard" / "fonts" / "ChillDuanSansVF.ttf"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--src", type=Path, default=find_source_font())
    parser.add_argument("--out", type=Path, default=OUT)
    args = parser.parse_args()

    if not args.src.is_file():
        print(f"missing source font: {args.src}", file=sys.stderr)
        return 1

    charset = unique_sorted(
        ascii_printable(),
        EXTRA_PUNCT_AND_SYMBOLS,
        gb2312_level1_chars(),
        scan_project_strings(),
    )
    cjk_count = sum(1 for c in charset if "\u4e00" <= c <= "\u9fff")
    size = build_subset(args.src, charset, args.out)
    print(f"wrote {args.out} ({size} bytes, {len(charset)} glyphs incl. {cjk_count} CJK)")
    if size > MAX_BYTES:
        print(f"subset exceeds budget {MAX_BYTES}: {size}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
