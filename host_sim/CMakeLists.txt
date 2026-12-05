# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
#
# 墨简 (PicoPure) 宿主机（macOS / Linux）模拟器 CMake 构建配置。
# PicoPure macOS / Linux host simulator CMake configuration.

cmake_minimum_required(VERSION 3.16)
project(picopure_sim C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(PP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(PP_CORE "${PP_ROOT}/components/picopure_core")

set(PP_CORE_SRCS
    "${PP_CORE}/memory/pp_arena.c"
    "${PP_CORE}/gfx/pp_qrcode.c"
    "${PP_CORE}/gfx/pp_canvas.c"
    "${PP_CORE}/gfx/pp_font.c"
    "${PP_CORE}/gfx/pp_image.c"
    "${PP_CORE}/cjk/pp_encoding.c"
    "${PP_CORE}/cjk/pp_typeset.c"
    "${PP_CORE}/dict/pp_dict.c"
    "${PP_CORE}/storage/pp_store.c"
    "${PP_CORE}/formats/pp_book.c"
    "${PP_CORE}/ui/pp_app.c"
    "${PP_CORE}/vendor/tjpgd.c"
)

add_executable(picopure_sim
    "board_host.c"
    ${PP_CORE_SRCS}
)

target_include_directories(picopure_sim PRIVATE
    "${PP_ROOT}/components/board_hal/include"
    "${PP_CORE}/include"
)

target_compile_options(picopure_sim PRIVATE -Wall -Wextra)
target_link_libraries(picopure_sim PRIVATE m)

find_package(SDL2 QUIET)
if(SDL2_FOUND)
    message(STATUS "SDL2 found: building interactive desktop window + CLI simulator")
    target_compile_definitions(picopure_sim PRIVATE PP_USE_SDL2=1)
    if(TARGET SDL2::SDL2)
        target_link_libraries(picopure_sim PRIVATE SDL2::SDL2)
    else()
        target_include_directories(picopure_sim PRIVATE ${SDL2_INCLUDE_DIRS})
        target_link_libraries(picopure_sim PRIVATE ${SDL2_LIBRARIES})
    endif()
else()
    message(STATUS "SDL2 not found: building zero-dependency CLI frame-exporter simulator")
endif()
