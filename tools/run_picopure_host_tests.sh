#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
#
# 一键编译并运行墨简 (PicoPure) 宿主机全栈回归测试与打包校验。
# Build and run the complete PicoPure host regression test suite and asset checks.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT_DIR}/host_sim/build"
mkdir -p "${OUT_DIR}"

CC_BIN="${CC:-cc}"
C_WARN_FLAGS=(-Wall -Wextra -Werror)
CC_MACROS="$("${CC_BIN}" -dM -E -x c /dev/null)"
if grep -q '__GNUC__' <<<"${CC_MACROS}" &&
   ! grep -q '__clang__' <<<"${CC_MACROS}"; then
    # 保留 GCC 较新截断与忽略返回值诊断，但不让跨平台宿主机套件因此失败。
    # Keep GCC's newer truncation and ignored-result diagnostics visible without failing the cross-platform host suite.
    C_WARN_FLAGS+=(-Wno-error=format-truncation -Wno-error=stringop-truncation -Wno-error=unused-result)
fi

echo "[1/3] Compiling picopure_host_test with -Wall -Wextra -Werror..."
"${CC_BIN}" -std=c11 -O2 "${C_WARN_FLAGS[@]}" \
    -I"${ROOT_DIR}/components/board_hal/include" \
    -I"${ROOT_DIR}/components/picopure_core/include" \
    "${ROOT_DIR}/tools/picopure_host_test.c" \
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
    -lm \
    -o "${OUT_DIR}/picopure_host_test"

echo "[2/3] Running C core & state machine regression tests..."
(cd "${ROOT_DIR}" && "${OUT_DIR}/picopure_host_test")

echo "[3/3] Running Python asset & firmware packaging verification..."
python3 "${ROOT_DIR}/tools/test_build_tools.py"

echo "[4/4] Rebuilding & smoke-testing host_sim CLI..."
bash "${ROOT_DIR}/host_sim/build_host.sh"
(cd "${ROOT_DIR}" && "${OUT_DIR}/picopure_sim" --smoke)
