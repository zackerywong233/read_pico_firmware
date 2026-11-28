#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Merge ESP32-S3 bootloader, partition table, otadata, app, and assets LittleFS image into full.bin."""

from __future__ import annotations

import argparse
import hashlib
import shlex
import shutil
import sys
from pathlib import Path

DEFAULT_PARTS = [
    (0x000000, "bootloader/bootloader.bin"),
    (0x008000, "partition_table/partition-table.bin"),
    (0x00F000, "ota_data_initial.bin"),
    (0x020000, "Read_Pico.bin"),
    (0x620000, "assets.bin"),
]


def parse_flash_args(build_dir: Path) -> list[tuple[int, Path]]:
    flash_args = build_dir / "flash_args"
    if not flash_args.is_file():
        parts: list[tuple[int, Path]] = []
        for offset, rel in DEFAULT_PARTS:
            fp = build_dir / rel
            if not fp.is_file() and rel == "Read_Pico.bin" and (build_dir / "picopure.bin").is_file():
                fp = build_dir / "picopure.bin"
            if fp.is_file():
                parts.append((offset, fp))
        return parts

    tokens = shlex.split(flash_args.read_text(encoding="utf-8"))
    parts = []
    i = 0
    while i + 1 < len(tokens):
        tok = tokens[i]
        if tok.startswith("0x") or tok.isdigit():
            offset = int(tok, 0)
            fp = build_dir / tokens[i + 1]
            parts.append((offset, fp))
            i += 2
        else:
            i += 1
    return sorted(parts, key=lambda item: item[0])


def merge_parts(parts: list[tuple[int, Path]], out_path: Path) -> int:
    if not parts:
        raise ValueError("no firmware segments found to merge")
    max_end = 0
    loaded: list[tuple[int, bytes, Path]] = []
    for offset, fp in sorted(parts, key=lambda item: item[0]):
        if not fp.is_file():
            raise FileNotFoundError(f"missing segment at 0x{offset:X}: {fp}")
        data = fp.read_bytes()
        if offset < max_end:
            raise ValueError(f"segment overlap at 0x{offset:X} ({fp})")
        max_end = offset + len(data)
        loaded.append((offset, data, fp))

    image = bytearray(b"\xFF" * max_end)
    for offset, data, _ in loaded:
        image[offset : offset + len(data)] = data

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)
    return len(image)


def sha256_hex(fp: Path) -> str:
    return hashlib.sha256(fp.read_bytes()).hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description="Merge PicoPure ESP32-S3 flash segments into full.bin.")
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--out-dir", type=Path, default=None)
    parser.add_argument("--version", type=str, default="v1.0")
    args = parser.parse_args()

    if args.out_dir is not None:
        out_dir = args.out_dir
        merged_out = args.out or (out_dir / "pico-os-merged.bin")
    else:
        merged_out = args.out or Path("dist/pico-os-merged.bin")
        out_dir = merged_out.parent

    try:
        parts = parse_flash_args(args.build_dir)
        total = merge_parts(parts, merged_out)
        outputs = [merged_out]

        app_bin = args.build_dir / "Read_Pico.bin"
        if not app_bin.is_file():
            app_bin = args.build_dir / "picopure.bin"
        if app_bin.is_file():
            ota_out = out_dir / "pico-os-app.bin"
            shutil.copy2(app_bin, ota_out)
            outputs.append(ota_out)

        sums_path = out_dir / "SHA256SUMS.txt"
        sums_lines = [f"{sha256_hex(p)}  {p.name}\n" for p in outputs]
        sums_path.write_text("".join(sums_lines), encoding="utf-8")
    except Exception as exc:
        print(f"build_firmware error: {exc}", file=sys.stderr)
        return 1

    print(f"merged {len(parts)} segments -> {merged_out} ({total} bytes)")
    for offset, fp in parts:
        print(f"  0x{offset:06X}  {fp.name:32s}  ({fp.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
