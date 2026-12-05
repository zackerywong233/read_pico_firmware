/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：Read Pico 板级后端内部共享接口（连接 board_read_pico.c 与无线/USB/OTA/VCOM 子模块）。
 *
 * English: Internal header connecting the Read Pico board_hal backend with its
 * on-demand Wi-Fi portal, TinyUSB MSC, offline OTA, and factory VCOM gate modules.
 *
 * 冻结：仅限 boards/read_pico_hal 与 main/app_main.c 调用。
 * Frozen: Internal to boards/read_pico_hal and main/app_main.c.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board_hal.h"
#include "read_pico_init.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 绑定已由 app_main 完成上电自检的底层硬件句柄并挂载 LittleFS 分区。
/// Bind initialized Read Pico hardware handles and mount LittleFS partitions.
bool pp_board_bind_hardware(read_pico_handle_t *hw, int16_t calibrated_vcom_mv);

/// 同步记录开机白灯覆盖态，避免 app_main 与 pp_app_init 重复发送 PMU LED 命令。
/// Sync wake-LED override state so pp_app_init skips duplicate PMU LED_SET commands.
void pp_board_mark_wake_led_active(bool active);

/// 出厂未标定 VCOM 时的拦截标定页（唯一允许调用 read_pico_pmu_vcom_set 的入口）。
/// Factory VCOM calibration gate when PMU VCOM is unset at manufacture.
int16_t pp_vcom_factory_gate(read_pico_handle_t *hw);

/// 无线扫码管理台内部实现。/ Internal on-demand Wi-Fi portal implementation.
bool pp_portal_impl_start(char *out_ssid, size_t ssid_cap,
                          char *out_pwd, size_t pwd_cap,
                          char *out_url, size_t url_cap,
                          bool *out_is_sta);
bool pp_portal_impl_poll(uint32_t *out_idle_remain_sec, char *out_status, size_t status_cap);
void pp_portal_impl_stop(void);
void pp_portal_impl_set_pin_required(bool required);
bool pp_portal_impl_get_pin(char *out_pin, size_t cap);

/// TinyUSB MSC 内部实现。/ Internal TinyUSB MSC implementation.
bool pp_msc_impl_start(void);
void pp_msc_impl_stop(void);
bool pp_msc_impl_active(void);
bool pp_msc_impl_is_mounted(void);

/// 本地 /sdcard/update.bin 离线安全升级内部实现。/ Internal offline OTA implementation.
bool pp_ota_impl_apply(const char *bin_path, char *err_buf, size_t err_cap);

#ifdef __cplusplus
}
#endif
