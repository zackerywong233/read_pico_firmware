/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：USB-C 免拔卡 U 盘模式实现：安全卸载本地 FATFS 并将 1-bit SDMMC 挂载至 TinyUSB MSC。
 *
 * English: Driverless USB-C Mass Storage Class (MSC) mode exposing the onboard
 * 1-bit MicroSD slot over TinyUSB while preventing dual-mount filesystem corruption.
 *
 * 冻结：开启前必须先同步卸载 /sdcard VFS；退出时按顺序释放 LUN、MSC 与 TinyUSB 驱动栈。
 * Frozen: Unmount /sdcard VFS before exposing blocks to TinyUSB MSC; tear down
 * storage handle, MSC driver, and TinyUSB stack cleanly before remounting locally.
 */

#include "pp_board_read_pico.h"

#include <stdlib.h>
#include <string.h>

#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "read_pico_board.h"
#include "read_pico_sd.h"
#include "sdmmc_cmd.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"

static const char *TAG = "pp_msc";

#define PP_SD_PIN_CLK GPIO_NUM_38
#define PP_SD_PIN_CMD GPIO_NUM_42
#define PP_SD_PIN_D0  GPIO_NUM_44

static sdmmc_card_t               *s_msc_card = NULL;
static tinyusb_msc_storage_handle_t s_msc_hdl = NULL;
static bool                        s_msc_on   = false;

static sdmmc_card_t *init_raw_sdmmc_card(void) {
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk   = PP_SD_PIN_CLK;
    slot.cmd   = PP_SD_PIN_CMD;
    slot.d0    = PP_SD_PIN_D0;
    slot.d1    = GPIO_NUM_NC;
    slot.d2    = GPIO_NUM_NC;
    slot.d3    = GPIO_NUM_NC;
    slot.cd    = GPIO_NUM_NC;
    slot.wp    = GPIO_NUM_NC;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    sdmmc_card_t *card = (sdmmc_card_t *)calloc(1, sizeof(sdmmc_card_t));
    if (!card) return NULL;

    if (sdmmc_host_init() != ESP_OK) {
        free(card);
        return NULL;
    }
    if (sdmmc_host_init_slot(host.slot, &slot) != ESP_OK) {
        (void)sdmmc_host_deinit();
        free(card);
        return NULL;
    }
    esp_err_t err = sdmmc_card_init(&host, card);
    if (err != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(150));
        host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        err = sdmmc_card_init(&host, card);
    }
    if (err != ESP_OK) {
        (void)sdmmc_host_deinit();
        free(card);
        return NULL;
    }
    return card;
}

bool pp_msc_impl_start(void) {
    if (s_msc_on) return true;
    read_pico_i2c_lock();
    bool sd_ok = read_pico_sd_present();
    read_pico_i2c_unlock();
    if (!sd_ok) return false;

    // 1. 先同步卸载本地 FATFS 挂载，确保本地与电脑主机互斥访问扇区。
    // 1. Sync & unmount local FATFS first so host PC and MCU never touch sectors concurrently.
    read_pico_i2c_lock();
    (void)read_pico_sd_sync();
    read_pico_i2c_unlock();

    // 2. 初始化原始 1-bit SDMMC 卡句柄。
    s_msc_card = init_raw_sdmmc_card();
    if (!s_msc_card) {
        ESP_LOGE(TAG, "Raw SDMMC init for USB MSC failed");
        return false;
    }

    // 3. 注册 TinyUSB MSC SDMMC 存储实例并安装 TinyUSB 驱动栈。
    const tinyusb_msc_storage_config_t storage_cfg = {
        .medium.card = s_msc_card,
    };
    if (tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_msc_hdl) != ESP_OK) {
        (void)sdmmc_host_deinit();
        free(s_msc_card);
        s_msc_card = NULL;
        return false;
    }

    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    if (tinyusb_driver_install(&tusb_cfg) != ESP_OK) {
        (void)tinyusb_msc_delete_storage(s_msc_hdl);
        s_msc_hdl = NULL;
        (void)sdmmc_host_deinit();
        free(s_msc_card);
        s_msc_card = NULL;
        return false;
    }

    s_msc_on = true;
    ESP_LOGI(TAG, "TinyUSB MSC started");
    return true;
}

void pp_msc_impl_stop(void) {
    if (!s_msc_on) return;
    if (s_msc_hdl) {
        (void)tinyusb_msc_delete_storage(s_msc_hdl);
        s_msc_hdl = NULL;
    }
    (void)tinyusb_driver_uninstall();
    if (s_msc_card) {
        (void)sdmmc_host_deinit();
        free(s_msc_card);
        s_msc_card = NULL;
    }
    s_msc_on = false;
    ESP_LOGI(TAG, "TinyUSB MSC stopped");
}

bool pp_msc_impl_active(void) {
    return s_msc_on;
}
