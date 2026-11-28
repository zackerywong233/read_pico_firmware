#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
# 一键备份小纸 Pico / Read Pico 整机 16MB 原厂 Flash 镜像。
# Back up the full 16MB factory flash image of Read Pico.

set -euo pipefail

PORT="${1:-}"
if [[ -z "${PORT}" ]]; then
    for candidate in /dev/cu.usbmodem* /dev/ttyACM*; do
        if [[ -e "${candidate}" ]]; then
            PORT="${candidate}"
            break
        fi
    done
fi

if [[ -z "${PORT}" ]]; then
    echo "Usage: $0 </dev/cu.usbmodemXXXX> [output.bin]" >&2
    exit 1
fi

STAMP="$(date +%Y%m%d_%H%M%S)"
OUT="${2:-read_pico_stock_backup_16mb_${STAMP}.bin}"

echo "Backing up 16MB flash from ${PORT} -> ${OUT} ..."
python3 -m esptool --chip esp32s3 --port "${PORT}" --baud 921600 \
    read-flash 0x0 0x1000000 "${OUT}"
echo "Backup complete: ${OUT}"
