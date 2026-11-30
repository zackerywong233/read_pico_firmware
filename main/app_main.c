/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：墨简 (PicoPure) ESP32-S3 硬件启动入口：
 *       1. 检测 RTC_NOINIT 坏书/坏字体崩溃防死循环哨兵（Crash Guard）；
 *       2. 初始化官方 Read Pico BSP（加速度计掉电、蜂鸣器静默，不初始化任何射频）；
 *       3. 从 CW32L010 PMU 读取出厂校准 VCOM 并校验 OTA 回滚状态；
 *       4. 挂载 LittleFS 安全分区并移交控制权给 picopure_core 主状态机。
 *
 * English: PicoPure ESP32-S3 boot entry point handling RTC_NOINIT Crash Guard,
 * Read Pico BSP initialization (0mA RF off, accelerometer sleeping), CW32L010
 * factory VCOM loading, OTA rollback confirmation, and LittleFS handoff.
 *
 * 冻结：严禁在开机路径启动 Wi-Fi 或蓝牙；VCOM 仅从 CW32L010 读取，绝不写死固定值。
 * Frozen: Never initialize Wi-Fi or Bluetooth on boot; load VCOM exclusively from CW32L010.
 */

#include <stdbool.h>
#include <stdint.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "pp_app.h"
#include "pp_board_read_pico.h"
#include "read_pico_board.h"
#include "read_pico_init.h"
#include "read_pico_pmu.h"
#include "sdkconfig.h"

static const char *TAG = "picopure";

extern RTC_NOINIT_ATTR uint32_t g_pp_boot_guard_magic;
extern RTC_NOINIT_ATTR uint8_t  g_pp_opening_in_progress;

static bool check_and_arm_crash_guard(void) {
    esp_reset_reason_t reason = esp_reset_reason();
    bool crashed_while_opening = (g_pp_boot_guard_magic == 0x5049434FU) &&
                                 (g_pp_opening_in_progress == 1U) &&
                                 (reason == ESP_RST_PANIC ||
                                  reason == ESP_RST_TASK_WDT ||
                                  reason == ESP_RST_INT_WDT);
    g_pp_boot_guard_magic    = 0x5049434FU;
    g_pp_opening_in_progress = 0U;
    if (crashed_while_opening) {
        ESP_LOGW(TAG, "Crash Guard triggered (reset reason=%d): entering Safe Mode", (int)reason);
    }
    return crashed_while_opening;
}

static void init_nvs_storage(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        (void)nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS init warning: %s", esp_err_to_name(err));
    }
}

static bool load_factory_vcom_from_pmu(int16_t *out_vcom_mv) {
    int mv = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (read_pico_pmu_vcom_get(&mv) == ESP_OK && mv >= 500 && mv <= 2500) {
            epd_set_vcom((uint16_t)mv);
            *out_vcom_mv = (int16_t)(-mv);
            ESP_LOGI(TAG, "Factory VCOM loaded from CW32L010 PMU: -%d mV", mv);
            return true;
        }
    }
    return false;
}

static void confirm_or_rollback_ota(bool boot_healthy) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    if (boot_healthy) {
        (void)esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "OTA image verified and confirmed");
    } else {
        ESP_LOGE(TAG, "Critical hardware check failed; rolling back OTA image");
        (void)esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

#if CONFIG_PM_ENABLE
static void init_power_management(void) {
    // 启用 240MHz <-> 80MHz 动态调频（保持 80MHz APB 稳定），关闭自动轻睡以免干扰 LCD DMA / USB-JTAG。
    // Enable 240MHz <-> 80MHz DFS (steady 80MHz APB) while keeping auto light-sleep off for LCD DMA/USB safety.
    const esp_pm_config_t pm_cfg = {
        .max_freq_mhz       = 240,
        .min_freq_mhz       = 80,
        .light_sleep_enable = false,
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure warning: %s", esp_err_to_name(err));
    }
}
#endif

void app_main(void) {
    const bool safe_mode = check_and_arm_crash_guard();
#if CONFIG_PM_ENABLE
    init_power_management();
#endif
    init_nvs_storage();

    static read_pico_handle_t s_hw;
    if (read_pico_init(&s_hw) != ESP_OK) {
        confirm_or_rollback_ota(false);
        return;
    }

    // 同步 PMU 运行就绪态并排空上电前残留按键事件，随后立即点亮白灯提示已响应唤醒
    if (s_hw.pmu_ready) {
        (void)read_pico_pmu_report_ready();
        (void)read_pico_pmu_refresh();
        read_pico_pmu_drain_events();
        // 立刻点亮 CW32L010 板载白灯作为开机/唤醒即时硬件响应（首屏刷出后自动释放）
        // Immediately illuminate CW32L010 onboard white LED as instant wake feedback.
        const uint8_t led_on[4] = { 2, 180, 60, 0 }; // color=WHITE(2), brightness=180, fade=60ms
        (void)read_pico_pmu_cmd(PMU_CMD_LED_SET, led_on, sizeof(led_on));
    }

    int16_t factory_vcom_mv = -1620;
    bool vcom_ok = s_hw.pmu_ready && load_factory_vcom_from_pmu(&factory_vcom_mv);
    if (s_hw.pmu_ready && !vcom_ok) {
        factory_vcom_mv = pp_vcom_factory_gate(&s_hw);
        vcom_ok = true;
    }

    if (!pp_board_bind_hardware(&s_hw, factory_vcom_mv)) {
        hal_pmu_set_wake_led(false);
        confirm_or_rollback_ota(false);
        return;
    }

    const pp_startup_opts_t opts = {
        .safe_mode_recovery = safe_mode,
        .factory_vcom_mv    = factory_vcom_mv,
    };
    if (!pp_app_init(&opts)) {
        ESP_LOGE(TAG, "pp_app_init failed; rolling back pending OTA if applicable");
        hal_pmu_set_wake_led(false);
        confirm_or_rollback_ota(false);
        esp_restart();
        return;
    }

    // 仅在硬件绑定与 pp_app_init() 完整成功后再确认新 OTA 镜像有效，避免启动崩溃被错误确认。
    // Confirm a pending OTA image only after both hardware binding and pp_app_init() succeed.
    confirm_or_rollback_ota(true);

    ESP_LOGI(TAG, "PicoPure UI ready (RF=OFF, VCOM=%dmV)", (int)factory_vcom_mv);
    pp_app_run_loop();
}
