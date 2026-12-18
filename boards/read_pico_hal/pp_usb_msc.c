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
#include "esp_private/usb_phy.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "read_pico_board.h"
#include "read_pico_sd.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"
#include "soc/soc_caps.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"

static const char *TAG = "pp_msc";

#define PP_SD_PIN_CLK GPIO_NUM_38
#define PP_SD_PIN_CMD GPIO_NUM_42
#define PP_SD_PIN_D0  GPIO_NUM_44

static sdmmc_card_t                 *s_msc_card     = NULL;
static tinyusb_msc_storage_handle_t  s_msc_hdl      = NULL;
static usb_phy_handle_t              s_jtag_phy     = NULL;
static volatile bool                 s_msc_on       = false;
static volatile bool                 s_msc_stopping = false;

// 切换 USB PHY 归属时静默/恢复 USB-Serial-JTAG 日志输出，避免 PHY 移交 OTG 后日志写满 TX FIFO 阻塞界面。
// Silence console logs while USB-OTG owns the shared internal PHY so USB-Serial-JTAG TX FIFO never stalls UI tasks.
static void silence_console_for_usb_otg(void) {
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_log_level_set("*", ESP_LOG_NONE);
#endif
}

static void restore_usb_serial_jtag_and_logs(void) {
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (!s_jtag_phy) {
        usb_phy_config_t jtag_cfg = {
            .controller = USB_PHY_CTRL_SERIAL_JTAG,
            .target     = USB_PHY_TARGET_INT,
        };
        (void)usb_new_phy(&jtag_cfg, &s_jtag_phy);
    }
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_log_level_set("*", (esp_log_level_t)CONFIG_LOG_DEFAULT_LEVEL);
    esp_log_level_set("epdiy", ESP_LOG_WARN);
#endif
}

static void release_saved_jtag_phy(void) {
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (s_jtag_phy) {
        (void)usb_del_phy(s_jtag_phy);
        s_jtag_phy = NULL;
    }
#endif
}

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
        // 降频重试前清零 card 结构体，避免首次高速探测残留脏状态。
        // Clear card struct before 20 MHz fallback retry to prevent stale state from failed 40 MHz init.
        memset(card, 0, sizeof(*card));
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

    // 1. 先同步卸载本地 FATFS 挂载（不持全局 I2C 锁以免阻塞触控），确保主机与 MCU 互斥访问扇区。
    // 1. Sync & unmount local FATFS first (without holding the global I2C lock) for exclusive sector ownership.
    esp_err_t sync_err = ESP_ERR_NOT_FINISHED;
    for (int attempt = 0; attempt < 200; ++attempt) {
        sync_err = read_pico_sd_sync();
        if (sync_err != ESP_ERR_NOT_FINISHED) break;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    if (sync_err != ESP_OK) {
        ESP_LOGW(TAG, "Local SD unmount busy (%s), aborting USB MSC start", esp_err_to_name(sync_err));
        return false;
    }

    // 2. 初始化原始 1-bit SDMMC 卡句柄。
    // 2. Initialize raw 1-bit SDMMC card handle for block-level MSC access.
    s_msc_card = init_raw_sdmmc_card();
    if (!s_msc_card) {
        ESP_LOGE(TAG, "Raw SDMMC init for USB MSC failed");
        return false;
    }

    // 3. 注册 TinyUSB MSC SDMMC 存储实例（显式指定挂载至 USB 主机）。
    // 3. Register SDMMC storage LUN explicitly exposed to USB host.
    const tinyusb_msc_storage_config_t storage_cfg = {
        .medium.card = s_msc_card,
        .mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB,
    };
    if (tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_msc_hdl) != ESP_OK) {
        (void)sdmmc_host_deinit();
        free(s_msc_card);
        s_msc_card = NULL;
        return false;
    }

    // 4. 在将共享内部 USB PHY (GPIO19/20) 移交给 TinyUSB OTG 之前，先静默 USB-Serial-JTAG 日志并释放已恢复的 JTAG PHY。
    // 4. Silence USB-Serial-JTAG logs & release saved JTAG PHY before handing GPIO19/20 to TinyUSB OTG.
    silence_console_for_usb_otg();
    release_saved_jtag_phy();

    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    if (tinyusb_driver_install(&tusb_cfg) != ESP_OK) {
        (void)tinyusb_msc_delete_storage(s_msc_hdl);
        s_msc_hdl = NULL;
        (void)tinyusb_msc_uninstall_driver();
        (void)sdmmc_host_deinit();
        free(s_msc_card);
        s_msc_card = NULL;
        restore_usb_serial_jtag_and_logs();
        return false;
    }

    s_msc_stopping = false;
    s_msc_on       = true;
    return true;
}

void pp_msc_impl_stop(void) {
    if (!s_msc_on) return;

    // 0. 立即标记正在退出，禁止后台输入监测任务在卸载 TinyUSB 期间并发调用 tud_mounted() 或误发拔线事件。
    // 0. Flag teardown immediately so input_monitor_task stops calling tud_mounted() and skips unplug detection.
    s_msc_stopping = true;

    // 1. 先断开 USB D+ 上拉，通知电脑主机立即脱机并停止后续 SCSI 读写请求。
    // 1. Soft-disconnect USB D+ pull-up first so the host stops sending new SCSI requests.
    (void)tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(120));

    // 2. 等待在途异步写入排空后删除 LUN 存储实例（避免 ESP_ERR_INVALID_STATE 强行释放卡片导致卡死）。
    // 2. Drain any in-flight deferred writes before deleting the LUN storage handle.
    if (s_msc_hdl) {
        for (int attempt = 0; attempt < 40; ++attempt) {
            if (tinyusb_msc_delete_storage(s_msc_hdl) == ESP_OK) {
                s_msc_hdl = NULL;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(25));
        }
    }

    // 3. 停止 TinyUSB 任务与 USB OTG 中断并释放 OTG PHY，随后彻底卸载 MSC 驱动层。
    // 3. Uninstall TinyUSB driver (stops tusb_task & OTG PHY), then finish MSC driver teardown.
    (void)tinyusb_driver_uninstall();
    if (s_msc_hdl) {
        (void)tinyusb_msc_delete_storage(s_msc_hdl);
        s_msc_hdl = NULL;
    }
    (void)tinyusb_msc_uninstall_driver();

    // 4. 释放 SDMMC 控制器，供退出后本地 FATFS 重新挂载。
    // 4. Release SDMMC host & card so local FATFS can remount /sdcard cleanly.
    if (s_msc_card) {
        (void)sdmmc_host_deinit();
        free(s_msc_card);
        s_msc_card = NULL;
    }

    s_msc_on       = false;
    s_msc_stopping = false;

    // 5. 将内部 USB PHY 切回 USB-Serial-JTAG 并恢复日志输出，确保退出 U 盘后无需硬重启即可再次连接串口/刷机。
    // 5. Re-attach internal USB PHY back to USB-Serial-JTAG and restore logs so serial/flashing works without reboot.
    restore_usb_serial_jtag_and_logs();
    ESP_LOGI(TAG, "TinyUSB MSC stopped");
}

bool pp_msc_impl_active(void) {
    return s_msc_on && !s_msc_stopping;
}

bool pp_msc_impl_is_mounted(void) {
    return s_msc_on && !s_msc_stopping && tud_mounted();
}
