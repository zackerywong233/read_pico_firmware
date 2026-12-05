# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: Apache-2.0

idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES picopure_core read_pico_hal read_pico read_pico_pmu
    PRIV_REQUIRES nvs_flash app_update esp_system esp_app_format esp_pm
)

# 将内置资产目录打包为只读 LittleFS 镜像并纳入烧录目标。
# Pack the built-in assets folder into a LittleFS partition image and include it in flash targets.
littlefs_create_partition_image(assets "${PROJECT_DIR}/assets" FLASH_IN_PROJECT)
