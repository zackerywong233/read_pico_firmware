#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Verify PicoPure asset invariants, partition layout, and merged firmware builder."""

import csv
import gzip
import pathlib
import subprocess
import sys
import tempfile
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent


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

    # LittleFS 2MB partition budget check (< 1.6 MB raw leaves > 400 KB metadata headroom)
    assert total < 1600 * 1024, f"assets total {total} exceeds 1.6MB budget"

    # Check portal_ui.html.gz decompresses cleanly and contains upload endpoints
    html = gzip.decompress((assets / "portal_ui.html.gz").read_bytes()).decode("utf-8")
    assert "/api/upload" in html and "墨简" in html, "portal_ui.html.gz missing core endpoints"

    # Check welcome_guide.epub is a valid EPUB with mimetype first & uncompressed
    with zipfile.ZipFile(assets / "welcome_guide.epub", "r") as zf:
        infos = zf.infolist()
        assert infos[0].filename == "mimetype" and infos[0].compress_type == zipfile.ZIP_STORED


def verify_build_firmware_packager() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        bdir = pathlib.Path(tmp) / "build"
        (bdir / "bootloader").mkdir(parents=True)
        (bdir / "partition_table").mkdir(parents=True)
        (bdir / "bootloader" / "bootloader.bin").write_bytes(b"\xE9\x01" + b"\xAA" * 254)
        (bdir / "partition_table" / "partition-table.bin").write_bytes(b"\xAA\x50" + b"\x00" * 254)
        (bdir / "ota_data_initial.bin").write_bytes(b"\xFF" * 8192)
        (bdir / "Read_Pico.bin").write_bytes(b"\xE9\x02" + b"\x55" * 4094)
        (bdir / "assets.bin").write_bytes(b"LFS!" + b"\x11" * 1020)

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
                "v1.0.0-test",
            ],
            check=True,
        )
        merged = dist / "pico-os-merged.bin"
        ota_bin = dist / "pico-os-app.bin"
        sha_txt = dist / "SHA256SUMS.txt"
        assert merged.is_file() and ota_bin.is_file() and sha_txt.is_file()
        raw = merged.read_bytes()
        assert raw[0:2] == b"\xE9\x01", "bootloader placed at 0x0"
        assert raw[0x8000:0x8002] == b"\xAA\x50", "partition table placed at 0x8000"
        assert raw[0x20000:0x20002] == b"\xE9\x02", "app placed at 0x20000"
        assert raw[0x620000:0x620004] == b"LFS!", "assets LittleFS placed at 0x620000"


def verify_web_flasher_and_ord1_spec() -> None:
    import json
    import shutil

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

    css = style_path.read_text(encoding="utf-8")
    assert "[hidden]" in css and "display: none !important" in css, (
        "web/style.css must preserve HTML hidden state against component display rules"
    )

    js = installer_path.read_text(encoding="utf-8")
    assert "0x303a" in js.lower(), "installer.js must filter Espressif VID 0x303A"
    assert "0x9000" in js.lower() and "0xf000" in js.lower() and "0x820000" in js.lower(), (
        "installer.js must align NVS and lfs_state slice boundaries with partitions.csv"
    )

    node_bin = shutil.which("node")
    if node_bin:
        check_js = (
            f"import({json.dumps(installer_path.as_uri())}).then(m => {{"
            "  if (!Array.isArray(m.READ_PICO_USB_FILTERS) || m.READ_PICO_USB_FILTERS[0].usbVendorId !== 0x303a) process.exit(1);"
            "  const img = new Uint8Array(0x840000);"
            "  img[0] = 0xE9;"
            "  const clean = m.buildFlashSegments(img, 'clean_erase');"
            "  if (clean.length !== 1 || clean[0].address !== 0 || clean[0].bytes.byteLength !== 0x840000) process.exit(2);"
            "  const keep = m.buildFlashSegments(img, 'keep_settings');"
            "  if (keep.length !== 2 || keep[0].address !== 0 || keep[0].bytes.byteLength !== 0x9000) process.exit(3);"
            "  if (keep[1].address !== 0xf000 || keep[1].bytes.byteLength !== (0x820000 - 0xf000)) process.exit(4);"
            "});"
        )
        subprocess.run([node_bin, "--input-type=module", "-e", check_js], check=True)


if __name__ == "__main__":
    verify_partition_table()
    verify_assets_budget()
    verify_build_firmware_packager()
    verify_web_flasher_and_ord1_spec()
    print("[test_build_tools.py] Partition table, assets, packager, ORD-1 spec & WebSerial flasher OK.")
