#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Generate compact 47,880-byte CP936/GBK -> UCS-2 binary lookup table."""

from __future__ import annotations

import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "assets" / "gbk_to_ucs2.bin"


def main() -> int:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    entries: list[int] = []
    for lead in range(0x81, 0xFF):
        for trail in list(range(0x40, 0x7F)) + list(range(0x80, 0xFF)):
            try:
                cp = ord(bytes([lead, trail]).decode("gb18030"))
                entries.append(cp if cp <= 0xFFFF else 0xFFFD)
            except UnicodeDecodeError:
                entries.append(0xFFFD)
    assert len(entries) == 126 * 190
    raw = struct.pack(f"<{len(entries)}H", *entries)
    OUT.write_bytes(raw)
    print(f"wrote {OUT} ({len(raw)} bytes, {len(entries)} codepoints)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
