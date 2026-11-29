# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "memory/pp_arena.c"
        "gfx/pp_qrcode.c"
        "gfx/pp_canvas.c"
        "gfx/pp_font.c"
        "gfx/pp_image.c"
        "cjk/pp_encoding.c"
        "cjk/pp_typeset.c"
        "dict/pp_dict.c"
        "storage/pp_store.c"
        "storage/pp_wifi_vault.c"
        "formats/pp_book.c"
        "ui/pp_app.c"
        "vendor/tjpgd.c"
    INCLUDE_DIRS "include"
    REQUIRES board_hal
    PRIV_REQUIRES esp_rom
)

# 若顶层以版本标签构建（如 v2.1.4），自动注入 PP_FW_VERSION 使机内版本与发布标签严格一致。
# Automatically stamp PP_FW_VERSION from PROJECT_VER on tagged release builds.
if(DEFINED PROJECT_VER AND "${PROJECT_VER}" MATCHES "^v[0-9]")
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PP_FW_VERSION="${PROJECT_VER}")
endif()

# ESP-IDF v6 GCC 会将有界字符串复制诊断提升为错误；保留诊断为警告。
# ESP-IDF v6 GCC promotes bounded string-copy diagnostics to errors; retain these diagnostics as warnings.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=format-truncation
    -Wno-error=stringop-truncation
)
