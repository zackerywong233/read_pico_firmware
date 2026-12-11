#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Verify PicoPure asset invariants, partition layout, bootable ESP32-S3 packager, and WebSerial flasher."""

from __future__ import annotations

import csv
import gzip
import hashlib
import json
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent


def make_synthetic_esp32s3_bootloader(flash_mode: int = 0x00, flash_size_freq: int = 0x1F) -> bytes:
    """Construct a valid-layout ESP32-S3 2nd-stage bootloader binary with 1 segment and appended SHA-256."""
    hdr = bytearray(24)
    hdr[0] = 0xE9  # magic
    hdr[1] = 0x01  # 1 segment
    hdr[2] = flash_mode
    hdr[3] = flash_size_freq
    struct.pack_into("<I", hdr, 4, 0x403C8000)  # entry_addr
    hdr[8] = 0xEE  # wp_pin disabled
    struct.pack_into("<H", hdr, 12, 0x0009)  # chip_id = ESP32-S3
    hdr[23] = 0x01  # hash_appended = 1

    seg_data = b"\x5A" * 128
    seg_hdr = struct.pack("<II", 0x3FCE0000, len(seg_data))
    body = bytearray(hdr + seg_hdr + seg_data)

    checksum = 0xEF
    for b in seg_data:
        checksum ^= b
    # Pad so (len(body) + 1) is 16-byte aligned, with checksum in the final padded byte.
    pad_total = ((len(body) + 1 + 15) & ~15) - len(body)
    body.extend(b"\x00" * (pad_total - 1))
    body.append(checksum)

    digest = hashlib.sha256(body).digest()
    return bytes(body) + digest


def verify_partition_table() -> None:
    part_csv = ROOT / "partitions.csv"
    assert part_csv.is_file(), "partitions.csv missing"
    rows = []
    with part_csv.open("r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            cols = [c.strip() for c in next(csv.reader([line]))]
            rows.append(cols)
    names = {r[0]: r for r in rows}
    for req in ("nvs", "otadata", "phy_init", "ota_0", "ota_1", "assets", "lfs_state", "coredump"):
        assert req in names, f"missing partition {req}"
    assert int(names["ota_0"][4], 16) == 0x300000, "ota_0 must be 3MB"
    assert int(names["ota_1"][4], 16) == 0x300000, "ota_1 must be 3MB"
    assert int(names["assets"][3], 16) == 0x620000, "assets offset must be 0x620000"
    assert int(names["assets"][4], 16) == 0x200000, "assets size must be 2MB"


def verify_sdkconfig_boot_invariants() -> None:
    sdk_def = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8")
    assert "CONFIG_ESPTOOLPY_FLASHMODE_DIO=y" in sdk_def, (
        "sdkconfig.defaults must boot in DIO mode for clean-erased ZB25VQ128 compatibility"
    )
    assert "CONFIG_ESPTOOLPY_FLASHMODE_QIO=y" not in sdk_def, (
        "sdkconfig.defaults must not force QIO in ROM bootloader"
    )
    assert "CONFIG_ESP_MAIN_TASK_STACK_SIZE=32768" in sdk_def, (
        "sdkconfig.defaults must allocate >=32KB main task stack"
    )


def verify_assets_budget() -> None:
    assets = ROOT / "assets"
    required = [
        "builtin_subset.ttf",
        "gbk_to_ucs2.bin",
        "welcome_guide.epub",
        "portal_ui.html.gz",
        "starter_dict.pdict",
    ]
    total = 0
    for name in required:
        p = assets / name
        assert p.is_file() and p.stat().st_size > 0, f"missing or empty asset: {name}"
        total += p.stat().st_size

    assert total < 1600 * 1024, f"assets total {total} exceeds 1.6MB budget"

    html = gzip.decompress((assets / "portal_ui.html.gz").read_bytes()).decode("utf-8")
    for ep in ("/api/upload", "/api/wallpaper", "/wallpapers", "/api/wifi_list", "/api/wifi_scan", "/api/wifi_config", "/api/wifi_delete"):
        assert ep in html, f"portal_ui.html.gz missing endpoint {ep}"
    assert "墨简 (PicoPure)" in html, "portal_ui.html.gz missing unified product name"

    with zipfile.ZipFile(assets / "welcome_guide.epub", "r") as zf:
        infos = zf.infolist()
        assert infos[0].filename == "mimetype" and infos[0].compress_type == zipfile.ZIP_STORED
        ch3 = zf.read("OEBPS/ch3.xhtml").decode("utf-8")
        for fmt in ("TXT", "EPUB", "Markdown", "MOBI", "FB2", "CBZ", "HTML", "RTF"):
            assert fmt in ch3, f"welcome_guide.epub Chapter 3 missing format {fmt}"

    # Verify zero missing UI glyphs in builtin_subset.ttf across core/HAL strings & welcome_guide.epub
    try:
        from fontTools.ttLib import TTFont
        import re

        ttf = TTFont(assets / "builtin_subset.ttf")
        cmap = ttf.getBestCmap()
        ttf.close()
        str_re = re.compile(r'"((?:\\.|[^"\\])*)"')
        cjk_re = re.compile(r"[\u4e00-\u9fff]")
        for folder in (ROOT / "components" / "picopure_core", ROOT / "boards" / "read_pico_hal"):
            for fp in sorted(folder.rglob("*.c")):
                for lineno, line in enumerate(fp.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
                    sline = line.strip()
                    if sline.startswith("//") or sline.startswith("*") or "ESP_LOG" in line:
                        continue
                    for m in str_re.finditer(line):
                        val = m.group(1).replace("\\n", "\n").replace("\\t", "\t").replace('\\"', '"')
                        if not cjk_re.search(val):
                            continue
                        for ch in val:
                            if ord(ch) >= 0x20 and ord(ch) not in cmap:
                                raise AssertionError(
                                    f"Missing glyph {ch!r} (U+{ord(ch):04X}) in builtin_subset.ttf at {fp}:{lineno}"
                                )
        with zipfile.ZipFile(assets / "welcome_guide.epub", "r") as zf:
            for name in zf.namelist():
                if name.endswith((".xhtml", ".ncx", ".opf")):
                    txt = re.sub(r"<[^>]+>", "", zf.read(name).decode("utf-8"))
                    for ch in txt:
                        if ord(ch) >= 0x20 and ord(ch) not in cmap:
                            raise AssertionError(
                                f"Missing glyph {ch!r} (U+{ord(ch):04X}) in welcome_guide.epub:{name}"
                            )
    except ImportError:
        pass


def verify_build_firmware_packager() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        bdir = pathlib.Path(tmp) / "build"
        (bdir / "bootloader").mkdir(parents=True)
        (bdir / "partition_table").mkdir(parents=True)

        # Simulate raw elf2image bootloader with QIO (0x00) + 2MB (0x1F) before merge patching,
        # AND a flash_args file that omitted 0x620000 assets.bin.
        raw_bl = make_synthetic_esp32s3_bootloader(flash_mode=0x00, flash_size_freq=0x1F)
        (bdir / "bootloader" / "bootloader.bin").write_bytes(raw_bl)
        (bdir / "partition_table" / "partition-table.bin").write_bytes(b"\xAA\x50" + b"\x00" * 254)
        (bdir / "ota_data_initial.bin").write_bytes(b"\xFF" * 8192)
        (bdir / "Read_Pico.bin").write_bytes(b"\xE9\x02" + b"\x55" * 4094)
        (bdir / "assets.bin").write_bytes(b"LFS!" + b"\x11" * 4092)
        (bdir / "flash_args").write_text(
            "--flash_mode dio --flash_freq 80m --flash_size 16MB\n"
            "0x0 bootloader/bootloader.bin\n"
            "0x8000 partition_table/partition-table.bin\n"
            "0xf000 ota_data_initial.bin\n"
            "0x20000 Read_Pico.bin\n",
            encoding="utf-8",
        )

        dist = pathlib.Path(tmp) / "dist"
        subprocess.run(
            [
                sys.executable,
                str(ROOT / "tools" / "build_firmware.py"),
                "--build-dir",
                str(bdir),
                "--out-dir",
                str(dist),
                "--version",
                "v2.1.1-test",
            ],
            check=True,
        )
        merged = dist / "pico-os-merged.bin"
        ota_bin = dist / "pico-os-app.bin"
        sha_txt = dist / "SHA256SUMS.txt"
        assert merged.is_file() and ota_bin.is_file() and sha_txt.is_file()

        # Verify --verify-only passes on the patched 16MB DIO merged image
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "build_firmware.py"), "--verify-only", str(merged)],
            check=True,
        )

        raw = merged.read_bytes()
        assert raw[0:2] == b"\xE9\x01", "bootloader placed at 0x0"
        assert raw[2] == 0x02, f"bootloader flash_mode patched to DIO (0x02), got 0x{raw[2]:02X}"
        assert raw[3] == 0x4F, f"bootloader flash_size_freq patched to 16MB/80m (0x4F), got 0x{raw[3]:02X}"
        bl_len = len(raw_bl)
        expect_sha = hashlib.sha256(raw[: bl_len - 32]).digest()
        assert raw[bl_len - 32 : bl_len] == expect_sha, "bootloader trailing SHA-256 recomputed cleanly"
        assert raw[0x8000:0x8002] == b"\xAA\x50", "partition table placed at 0x8000"
        assert raw[0x20000:0x20002] == b"\xE9\x02", "app placed at 0x20000"
        assert raw[0x620000:0x620004] == b"LFS!", "assets LittleFS auto-included at 0x620000"

        # Verify --verify-only rejects corrupted bootloader trailing SHA-256
        corrupt = dist / "corrupt-sha.bin"
        bad = bytearray(raw)
        bad[bl_len - 1] ^= 0xFF
        corrupt.write_bytes(bad)
        res_bad = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "build_firmware.py"), "--verify-only", str(corrupt)],
            capture_output=True,
        )
        assert res_bad.returncode != 0, "build_firmware.py must reject corrupt bootloader SHA-256"

        # Verify merge_parts rejects oversized assets partition (> 2MB)
        over_dir = pathlib.Path(tmp) / "over"
        shutil.copytree(bdir, over_dir)
        (over_dir / "assets.bin").write_bytes(b"LFS!" + b"\x11" * (0x200000))
        res_over = subprocess.run(
            [
                sys.executable,
                str(ROOT / "tools" / "build_firmware.py"),
                "--build-dir",
                str(over_dir),
                "--out-dir",
                str(pathlib.Path(tmp) / "dist_over"),
            ],
            capture_output=True,
        )
        assert res_over.returncode != 0, "build_firmware.py must reject assets > 2MB partition limit"


def can_execute_node(node_bin: str | None) -> bool:
    if not node_bin:
        return False
    try:
        res = subprocess.run([node_bin, "-e", "process.exit(0)"], capture_output=True)
        return res.returncode == 0
    except OSError:
        return False


def verify_web_flasher_and_ord1_spec() -> None:
    spec = ROOT / "docs" / "READING_DATA_SPEC.md"
    assert spec.is_file(), "docs/READING_DATA_SPEC.md missing"
    spec_txt = spec.read_text(encoding="utf-8")
    for token in ("ORD-1", "SPEC_V1.txt", "progress.tsv", "daily_stats.tsv", "excerpts.jsonl"):
        assert token in spec_txt, f"READING_DATA_SPEC.md missing {token}"

    manifest_path = ROOT / "web" / "manifest.json"
    index_path = ROOT / "web" / "index.html"
    style_path = ROOT / "web" / "style.css"
    installer_path = ROOT / "web" / "installer.js"
    for p in (manifest_path, index_path, style_path, installer_path):
        assert p.is_file() and p.stat().st_size > 0, f"missing web file: {p}"

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    assert manifest["name"] == "小纸 Pico · 墨简 (PicoPure)"
    assert manifest["builds"][0]["chipFamily"] == "ESP32-S3"
    assert manifest["builds"][0]["parts"][0]["path"] == "./pico-os-merged.bin"

    html = index_path.read_text(encoding="utf-8")
    for required_id in (
        'id="features"',
        'id="btn-connect-filtered"',
        'id="device-info-grid"',
        'data-mode-card="clean_erase"',
        'data-mode-card="keep_settings"',
        'id="progress-bar-fill"',
        'id="post-flash-guide"',
    ):
        assert required_id in html, f"web/index.html missing {required_id}"
    assert "墨简 (PicoPure)" in html, "web/index.html must use unified firmware name 墨简 (PicoPure)"

    css = style_path.read_text(encoding="utf-8")
    assert "[hidden]" in css and "display: none !important" in css, (
        "web/style.css must preserve HTML hidden state against component display rules"
    )

    js = installer_path.read_text(encoding="utf-8")
    assert "0x303a" in js.lower(), "installer.js must filter Espressif VID 0x303A"
    assert "0x9000" in js.lower() and "0xf000" in js.lower() and "0x820000" in js.lower(), (
        "installer.js must align NVS and lfs_state slice boundaries with partitions.csv"
    )
    assert "normalizeBootloaderHeader" in js and "resetEsp32S3ToApp" in js, (
        "installer.js must normalize ESP32-S3 bootloader header and execute USB-JTAG exit-download reset"
    )
    assert "flashSetParameters" in js, "installer.js must sync 16MB SPI flash parameters"

    node_bin = shutil.which("node")
    if can_execute_node(node_bin):
        check_js = (
            f"import({json.dumps(installer_path.as_uri())}).then(async m => {{"
            "  if (!Array.isArray(m.READ_PICO_USB_FILTERS) || m.READ_PICO_USB_FILTERS[0].usbVendorId !== 0x303a) process.exit(1);"
            "  /* Build realistic 0xFF-padded merged image with 5MB gap between app (0x20000..0x120000) and assets (0x620000..0x720000) */"
            "  const img = new Uint8Array(0x820000).fill(0xFF);"
            "  img[0] = 0xE9; img[1] = 1; img[2] = 0x00; img[3] = 0x1F; img[12] = 0x09; img[13] = 0x00; img[23] = 0x01;"
            "  img[28] = 16; /* 16-byte bootloader segment */"
            "  img.fill(0x5A, 32, 48);"
            "  img[0x8000] = 0xAA; img[0x8001] = 0x50;"
            "  img.fill(0xA5, 0x20000, 0x120000); img[0x20000] = 0xE9;"
            "  img.fill(0x3C, 0x620000, 0x720000);"
            "  const norm = await m.normalizeBootloaderHeader(img);"
            "  if (norm[2] !== 0x02 || norm[3] !== 0x4F) process.exit(2);"
            "  const clean = m.buildFlashSegments(norm, 'clean_erase');"
            "  if (clean.length !== 4) process.exit(3);"
            "  if (clean[0].address !== 0 || clean[0].bytes.byteLength !== 0x1000) process.exit(4);"
            "  if (clean[1].address !== 0x8000 || clean[1].bytes.byteLength !== 0x1000) process.exit(5);"
            "  if (clean[2].address !== 0x20000 || clean[2].bytes.byteLength !== 0x100000) process.exit(6);"
            "  if (clean[3].address !== 0x620000 || clean[3].bytes.byteLength !== 0x100000) process.exit(7);"
            "  const keep = m.buildFlashSegments(norm, 'keep_settings');"
            "  /* keep_settings: boot(0x0), pt(0x8000), otadata(0xf000), app(0x20000), plus 8x256KB full assets coverage */"
            "  if (keep.length !== 12) process.exit(8);"
            "  if (keep[0].address !== 0 || keep[0].bytes.byteLength !== 0x1000) process.exit(9);"
            "  if (keep[1].address !== 0x8000 || keep[1].bytes.byteLength !== 0x1000) process.exit(10);"
            "  if (keep[2].address !== 0xf000 || keep[2].bytes.byteLength !== 0x2000) process.exit(11);"
            "  if (keep[3].address !== 0x20000 || keep[3].bytes.byteLength !== 0x100000) process.exit(12);"
            "  /* Interior 32KB 0xFF MMU alignment gap inside app must stay contiguous in keep_settings */"
            "  const gapped = new Uint8Array(norm); gapped.fill(0xFF, 0x40000, 0x48000);"
            "  const keepGap = m.buildFlashSegments(gapped, 'keep_settings');"
            "  if (keepGap.length !== 12 || keepGap[3].address !== 0x20000 || keepGap[3].bytes.byteLength !== 0x100000) process.exit(18);"
            "  let assetsEnd = 0x620000;"
            "  for (let i = 4; i < keep.length; i++) {"
            "    if (keep[i].address !== assetsEnd || keep[i].bytes.byteLength !== 0x40000) process.exit(13);"
            "    assetsEnd += keep[i].bytes.byteLength;"
            "  }"
            "  if (assetsEnd !== 0x820000) process.exit(16);"
            "  /* Reject corrupt partition table or app magic */"
            "  const badPt = new Uint8Array(norm); badPt[0x8000] = 0x00;"
            "  let ptRejected = false; try { m.buildFlashSegments(badPt, 'keep_settings'); } catch (_) { ptRejected = true; }"
            "  if (!ptRejected) process.exit(17);"
            "  /* Verify NVS (0x9000..0xF000) and lfs_state (0x820000+) are never overlapped in keep_settings */"
            "  for (const seg of keep) {"
            "    const end = seg.address + seg.bytes.byteLength;"
            "    if (seg.address < 0xf000 && end > 0x9000) process.exit(14);"
            "    if (end > 0x820000) process.exit(15);"
            "  }"
            "  const ops = [];"
            "  await m.resetEsp32S3ToApp({ setDTR: async v => ops.push('DTR:' + v), setRTS: async v => ops.push('RTS:' + v) });"
            "  if (ops.join(',') !== 'DTR:false,RTS:false,DTR:false,RTS:true,DTR:false,RTS:false') process.exit(16);"
            "});"
        )
        subprocess.run([node_bin, "--input-type=module", "-e", check_js], check=True)


if __name__ == "__main__":
    verify_partition_table()
    verify_sdkconfig_boot_invariants()
    verify_assets_budget()
    verify_build_firmware_packager()
    verify_web_flasher_and_ord1_spec()
    print("[test_build_tools.py] Partition table, DIO/16MB boot header, assets, ORD-1 spec & WebSerial flasher OK.")
