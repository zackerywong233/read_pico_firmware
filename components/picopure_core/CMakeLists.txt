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
        "formats/pp_book.c"
        "ui/pp_app.c"
        "vendor/tjpgd.c"
    INCLUDE_DIRS "include"
    REQUIRES board_hal
    PRIV_REQUIRES esp_rom
)
