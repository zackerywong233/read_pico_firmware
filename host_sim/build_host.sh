#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
#
# 零 CMake 依赖的一键宿主机模拟器编译脚本（自动探测可选 SDL2）。
# Zero-CMake host build script for PicoPure simulator (auto-detects optional SDL2).

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT_DIR}/host_sim/build"
mkdir -p "${OUT_DIR}"

CC_BIN="${CC:-cc}"
C_WARN_FLAGS=(-Wall -Wextra -Werror)
CC_MACROS="$("${CC_BIN}" -dM -E -x c /dev/null)"
if grep -q '__GNUC__' <<<"${CC_MACROS}" &&
   ! grep -q '__clang__' <<<"${CC_MACROS}"; then
    # 与宿主机回归套件保持一致，并将 GCC 诊断保留为警告。
    # Match the host regression suite while retaining GCC diagnostics as warnings.
    C_WARN_FLAGS+=(-Wno-error=format-truncation -Wno-error=stringop-truncation -Wno-error=unused-result)
fi
CFLAGS=(-std=c11 -O2 "${C_WARN_FLAGS[@]}"
        -I"${ROOT_DIR}/components/board_hal/include"
        -I"${ROOT_DIR}/components/picopure_core/include")
LDFLAGS=(-lm)

if command -v sdl2-config >/dev/null 2>&1; then
    # shellcheck disable=SC2207
    SDL_CFLAGS=($(sdl2-config --cflags))
    # shellcheck disable=SC2207
    SDL_LIBS=($(sdl2-config --libs))
    CFLAGS+=(-DPP_USE_SDL2=1 "${SDL_CFLAGS[@]}")
    LDFLAGS+=("${SDL_LIBS[@]}")
    echo "[host_sim] Building with interactive SDL2 window support..."
else
    echo "[host_sim] Building zero-dependency headless CLI + PGM frame exporter..."
fi

"${CC_BIN}" "${CFLAGS[@]}" \
    "${ROOT_DIR}/host_sim/board_host.c" \
    "${ROOT_DIR}/components/picopure_core/memory/pp_arena.c" \
    "${ROOT_DIR}/components/picopure_core/gfx/pp_qrcode.c" \
    "${ROOT_DIR}/components/picopure_core/gfx/pp_canvas.c" \
    "${ROOT_DIR}/components/picopure_core/gfx/pp_font.c" \
    "${ROOT_DIR}/components/picopure_core/gfx/pp_image.c" \
    "${ROOT_DIR}/components/picopure_core/cjk/pp_encoding.c" \
    "${ROOT_DIR}/components/picopure_core/cjk/pp_typeset.c" \
    "${ROOT_DIR}/components/picopure_core/dict/pp_dict.c" \
    "${ROOT_DIR}/components/picopure_core/storage/pp_store.c" \
    "${ROOT_DIR}/components/picopure_core/storage/pp_wifi_vault.c" \
    "${ROOT_DIR}/components/picopure_core/formats/pp_book.c" \
    "${ROOT_DIR}/components/picopure_core/ui/pp_app.c" \
    "${ROOT_DIR}/components/picopure_core/vendor/tjpgd.c" \
    "${LDFLAGS[@]}" \
    -o "${OUT_DIR}/picopure_sim"

echo "[host_sim] Built ${OUT_DIR}/picopure_sim"
