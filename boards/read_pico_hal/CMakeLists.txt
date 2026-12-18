# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: Apache-2.0

idf_component_register(
    SRCS
        "board_read_pico.c"
        "pp_wifi_portal.c"
        "pp_usb_msc.c"
        "pp_ota_local.c"
        "pp_vcom_gate.c"
    INCLUDE_DIRS "include"
    REQUIRES board_hal read_pico read_pico_pmu epdiy e0470_epaper_waveform cst836u
    PRIV_REQUIRES
        picopure_core
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        nvs_flash
        app_update
        esp_timer
        esp_hw_support
        esp_pm
        esp_system
        heap
        esp_driver_gpio
        esp_driver_sdmmc
        sdmmc
        fatfs
        espressif__mdns
)

# ESP-IDF v6 GCC promotes bounded string-copy diagnostics to errors; retain these diagnostics as warnings.
# ESP-IDF v6 GCC 会将有界字符串复制诊断提升为错误；保留诊断为警告。
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=format-truncation
    -Wno-error=stringop-truncation
)
