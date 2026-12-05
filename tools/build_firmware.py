#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Merge ESP32-S3 bootloader, partition table, otadata, app, and assets LittleFS image into a bootable full image."""

from __future__ import annotations

import argparse
import hashlib
import json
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

# 与 partitions.csv 严格对齐的分区最大容量上限 / Partition max byte limits matching partitions.csv
PARTITION_MAX_SIZES = {
    0x000000: 0x008000,  # bootloader (0x0..0x8000)
    0x008000: 0x001000,  # partition table (0x8000..0x9000)
    0x00F000: 0x002000,  # otadata (0xF000..0x11000)
    0x020000: 0x300000,  # ota_0 (3 MB)
    0x620000: 0x200000,  # assets LittleFS (2 MB)
}
MERGED_MAX_END = 0x820000  # 严禁越界覆盖 lfs_state (0x820000+) / Never spill into lfs_state

FLASH_MODES = {
    "qio": 0x00,
    "qout": 0x01,
    "dio": 0x02,
    "dout": 0x03,
    "fast_read": 0x04,
    "slow_read": 0x05,
}

# ESP32-S3 2nd-stage image header flash size encoding (upper nibble of byte 3).
ESP32S3_FLASH_SIZES = {
    "1mb": 0x0,
    "2mb": 0x1,
    "4mb": 0x2,
    "8mb": 0x3,
    "16mb": 0x4,
    "32mb": 0x5,
    "64mb": 0x6,
    "128mb": 0x7,
}

# ESP32-S3 2nd-stage image header SPI speed encoding (lower nibble of byte 3).
# Note: 120MHz HPM boots in 80MHz ROM/bootloader header mode (0xF) before HPM init.
ESP32S3_FLASH_FREQS = {
    "40m": 0x0,
    "26m": 0x1,
    "20m": 0x2,
    "80m": 0xF,
    "120m": 0xF,
}


def resolve_default_part(build_dir: Path, rel: str) -> Path:
    fp = build_dir / rel
    if not fp.is_file() and rel == "Read_Pico.bin" and (build_dir / "picopure.bin").is_file():
        return build_dir / "picopure.bin"
    return fp


def parse_flash_spec(build_dir: Path) -> tuple[list[tuple[int, Path]], dict[str, str]]:
    opts = {
        "flash_mode": "dio",
        "flash_freq": "80m",
        "flash_size": "16MB",
    }
    by_offset: dict[int, Path] = {}

    flasher_json = build_dir / "flasher_args.json"
    if flasher_json.is_file():
        meta = json.loads(flasher_json.read_text(encoding="utf-8"))
        extra = meta.get("extra_esptool_args") or {}
        for key in ("flash_mode", "flash_freq", "flash_size"):
            val = extra.get(key)
            if val and str(val).strip().lower() != "keep":
                opts[key] = str(val)
        flash_settings = meta.get("flash_settings") or {}
        for key in ("flash_mode", "flash_freq", "flash_size"):
            val = flash_settings.get(key)
            if val and str(val).strip().lower() != "keep":
                opts[key] = str(val)
        for off_str, rel_path in (meta.get("flash_files") or {}).items():
            by_offset[int(off_str, 0)] = build_dir / rel_path
    else:
        arg_file = build_dir / "flash_project_args"
        if not arg_file.is_file():
            arg_file = build_dir / "flash_args"
        if arg_file.is_file():
            tokens = shlex.split(arg_file.read_text(encoding="utf-8"))
            i = 0
            while i < len(tokens):
                tok = tokens[i]
                if tok in ("--flash_mode", "--flash-mode") and i + 1 < len(tokens):
                    opts["flash_mode"] = tokens[i + 1]
                    i += 2
                elif tok in ("--flash_freq", "--flash-freq") and i + 1 < len(tokens):
                    opts["flash_freq"] = tokens[i + 1]
                    i += 2
                elif tok in ("--flash_size", "--flash-size") and i + 1 < len(tokens):
                    opts["flash_size"] = tokens[i + 1]
                    i += 2
                elif (tok.startswith("0x") or tok.isdigit()) and i + 1 < len(tokens):
                    by_offset[int(tok, 0)] = build_dir / tokens[i + 1]
                    i += 2
                else:
                    i += 1

    # Always ensure mandatory partitions (especially 0x620000 assets.bin) are included when built.
    for offset, rel in DEFAULT_PARTS:
        if offset not in by_offset:
            fp = resolve_default_part(build_dir, rel)
            if fp.is_file():
                by_offset[offset] = fp

    return sorted(by_offset.items(), key=lambda item: item[0]), opts


def patch_esp32s3_bootloader_header(data: bytes, opts: dict[str, str]) -> bytes:
    """Patch ESP32-S3 2nd-stage bootloader flash mode/size/freq bytes and update trailing SHA-256."""
    if len(data) < 24 or data[0] != 0xE9:
        return data

    # Patch when image carries ESP32-S3 chip_id (0x0009 LE at bytes 12..13).
    chip_id = data[12] | (data[13] << 8)
    if chip_id != 0x0009:
        return data

    mode_key = opts.get("flash_mode", "dio").strip().lower()
    size_key = opts.get("flash_size", "16MB").strip().lower()
    freq_key = opts.get("flash_freq", "80m").strip().lower()

    mode_byte = FLASH_MODES.get(mode_key, FLASH_MODES["dio"])
    size_nib = ESP32S3_FLASH_SIZES.get(size_key, ESP32S3_FLASH_SIZES["16mb"])
    freq_nib = ESP32S3_FLASH_FREQS.get(freq_key, ESP32S3_FLASH_FREQS["80m"])
    size_freq_byte = ((size_nib & 0x0F) << 4) | (freq_nib & 0x0F)

    if data[2] == mode_byte and data[3] == size_freq_byte:
        return data

    buf = bytearray(data)
    buf[2] = mode_byte
    buf[3] = size_freq_byte
    # Extended header byte 23: hash_appended == 1 -> last 32 bytes are SHA-256 over preceding bytes.
    if buf[23] == 0x01 and len(buf) >= 56:
        buf[-32:] = hashlib.sha256(buf[:-32]).digest()
    return bytes(buf)


def merge_parts(
    parts: list[tuple[int, Path]], out_path: Path, opts: dict[str, str] | None = None
) -> int:
    if not parts:
        raise ValueError("no firmware segments found to merge")
    max_end = 0
    loaded: list[tuple[int, bytes, Path]] = []
    for offset, fp in sorted(parts, key=lambda item: item[0]):
        if not fp.is_file():
            raise FileNotFoundError(f"missing segment at 0x{offset:X}: {fp}")
        data = fp.read_bytes()
        if offset == 0x0 and opts is not None:
            data = patch_esp32s3_bootloader_header(data, opts)
        if offset < max_end:
            raise ValueError(f"segment overlap at 0x{offset:X} ({fp})")
        limit = PARTITION_MAX_SIZES.get(offset)
        if limit is not None and len(data) > limit:
            raise ValueError(
                f"segment at 0x{offset:X} ({fp.name}) size {len(data)} exceeds partition limit 0x{limit:X}"
            )
        max_end = offset + len(data)
        if max_end > MERGED_MAX_END:
            raise ValueError(
                f"merged image end 0x{max_end:X} exceeds lfs_state boundary 0x{MERGED_MAX_END:X}"
            )
        loaded.append((offset, data, fp))

    image = bytearray(b"\xFF" * max_end)
    for offset, data, _ in loaded:
        image[offset : offset + len(data)] = data

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)
    return len(image)


def verify_esp_image_sha256(img: bytes, max_region: int) -> None:
    """Verify trailing SHA-256 digest of an ESP-IDF image when hash_appended (byte 23) == 1."""
    if len(img) < 24 or img[0] != 0xE9 or img[23] != 0x01:
        return
    seg_count = img[1]
    if seg_count == 0 or seg_count > 16:
        raise ValueError(f"invalid bootloader segment count: {seg_count}")
    pos = 24
    for _ in range(seg_count):
        if pos + 8 > max_region or pos + 8 > len(img):
            raise ValueError("bootloader segment header exceeds partition boundary")
        seg_len = int.from_bytes(img[pos + 4 : pos + 8], "little")
        pos += 8 + seg_len
        if pos > max_region or pos > len(img):
            raise ValueError("bootloader segment payload exceeds partition boundary")
    padded_end = (pos + 1 + 15) & ~15
    if padded_end + 32 > max_region or padded_end + 32 > len(img):
        raise ValueError("bootloader trailing SHA-256 exceeds partition boundary")
    expect = hashlib.sha256(img[:padded_end]).digest()
    actual = img[padded_end : padded_end + 32]
    if actual != expect:
        raise ValueError("bootloader trailing SHA-256 checksum mismatch")


def verify_merged_image(merged_path: Path, require_s3_16mb_dio: bool = False) -> None:
    raw = merged_path.read_bytes()
    if len(raw) < 0x620100:
        raise ValueError(f"merged image too small ({len(raw)} bytes): missing 0x620000 assets partition")
    if len(raw) > MERGED_MAX_END:
        raise ValueError(f"merged image size 0x{len(raw):X} exceeds 0x{MERGED_MAX_END:X} (lfs_state boundary)")
    if raw[0] != 0xE9:
        raise ValueError("merged image missing 0xE9 bootloader magic at 0x000000")
    if raw[0x8000:0x8002] != b"\xAA\x50":
        raise ValueError("merged image missing 0xAA50 partition table magic at 0x008000")
    if raw[0x20000] != 0xE9:
        raise ValueError("merged image missing 0xE9 app magic at 0x020000")
    if all(b == 0xFF for b in raw[0x620000:0x621000]):
        raise ValueError("merged image has blank (0xFF) assets LittleFS partition at 0x620000")

    verify_esp_image_sha256(raw[:0x8000], 0x8000)

    chip_id = raw[12] | (raw[13] << 8)
    if require_s3_16mb_dio or chip_id == 0x0009:
        if chip_id != 0x0009:
            raise ValueError(f"unexpected bootloader chip_id 0x{chip_id:04X} (expected ESP32-S3 0x0009)")
        if raw[2] != FLASH_MODES["dio"]:
            raise ValueError(f"bootloader flash_mode byte is 0x{raw[2]:02X}, expected DIO (0x02)")
        if (raw[3] >> 4) != ESP32S3_FLASH_SIZES["16mb"]:
            raise ValueError(
                f"bootloader flash_size nibble is 0x{raw[3] >> 4:X}, expected 16MB (0x4)"
            )


def sha256_hex(fp: Path) -> str:
    return hashlib.sha256(fp.read_bytes()).hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description="Merge PicoPure ESP32-S3 flash segments into full.bin.")
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--out-dir", type=Path, default=None)
    parser.add_argument("--version", type=str, default="v2.1.4")
    parser.add_argument(
        "--strict-s3",
        action="store_true",
        help="Require ESP32-S3 16MB DIO bootloader header during merge verification.",
    )
    parser.add_argument(
        "--verify-only",
        type=Path,
        default=None,
        help="Verify an existing merged binary (e.g. produced by idf.py merge-bin) instead of merging.",
    )
    args = parser.parse_args()

    if args.verify_only is not None:
        try:
            verify_merged_image(args.verify_only, require_s3_16mb_dio=True)
            print(f"verified bootable ESP32-S3 16MB DIO merged image: {args.verify_only}")
            return 0
        except Exception as exc:
            print(f"merged image verification failed: {exc}", file=sys.stderr)
            return 1

    if args.out_dir is not None:
        out_dir = args.out_dir
        merged_out = args.out or (out_dir / "pico-os-merged.bin")
    else:
        merged_out = args.out or Path("dist/pico-os-merged.bin")
        out_dir = merged_out.parent

    try:
        parts, opts = parse_flash_spec(args.build_dir)
        total = merge_parts(parts, merged_out, opts)
        verify_merged_image(merged_out, require_s3_16mb_dio=args.strict_s3)
        outputs = [merged_out]

        app_bin = resolve_default_part(args.build_dir, "Read_Pico.bin")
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

    print(
        f"merged {len(parts)} segments -> {merged_out} ({total} bytes, "
        f"mode={opts['flash_mode']}, size={opts['flash_size']}, freq={opts['flash_freq']})"
    )
    for offset, fp in parts:
        print(f"  0x{offset:06X}  {fp.name:32s}  ({fp.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
