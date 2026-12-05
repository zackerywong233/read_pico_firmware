/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：纯本地离线固件升级（从 /sdcard/update.bin 流式写入备用 OTA 槽位并带回滚保护重启）。
 *
 * English: Local offline firmware update streaming /sdcard/update.bin into the
 * inactive OTA slot with automatic bootloader rollback protection.
 *
 * 冻结：零联网依赖；写入完成校验通过后才切换启动分区。
 * Frozen: Zero network dependency; switch boot partition only after full image verification.
 */

#include "pp_board_read_pico.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"

static const char *TAG = "pp_ota";

bool pp_ota_impl_apply(const char *bin_path, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    if (!bin_path || !bin_path[0]) return false;

    // 底层 OTA 低电护航：无法获取电量（fail-closed）或未充电且电量 <30%（含 0%）时禁止擦写闪存。
    // Hardware-level low-battery OTA gate (fail-closed): block flash writes if PMU unavailable or <30% unplugged.
    hal_pmu_status_t pmu;
    if (!hal_pmu_get_status(&pmu)) {
        if (err_buf) snprintf(err_buf, err_cap, "无法读取电量，禁止升级");
        return false;
    }
    if (!pmu.is_charging && pmu.battery_percent < 30U) {
        if (err_buf) snprintf(err_buf, err_cap, "电量低于 30%%，请先充电");
        return false;
    }

    FILE *fp = fopen(bin_path, "rb");
    if (!fp) {
        if (err_buf) snprintf(err_buf, err_cap, "未找到 update.bin");
        return false;
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "OTA 分区不可用");
        return false;
    }

    // 擦除备用 OTA 分区前先校验 ESP32-S3 镜像头 (0xE9 + chip_id=0x0009) 与 app_desc 魔数 (0xABCD5432)，
    // 防止误刷整包合并镜像、bootloader 或损坏文件白白擦除备用槽。
    // Pre-validate ESP32-S3 image header (0xE9 + chip_id=0x0009) and esp_app_desc_t magic before erasing OTA slot.
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "固件读取失败");
        return false;
    }
    long fsz = ftell(fp);
    if (fsz < 288L || (uint64_t)fsz > (uint64_t)update_part->size || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "镜像尺寸非法（需单槽 app 固件）");
        return false;
    }
    uint8_t hdr[288];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "固件读取失败");
        return false;
    }
    const uint16_t chip_id = (uint16_t)hdr[12] | ((uint16_t)hdr[13] << 8);
    const uint32_t app_desc_magic = (uint32_t)hdr[32] | ((uint32_t)hdr[33] << 8) |
                                    ((uint32_t)hdr[34] << 16) | ((uint32_t)hdr[35] << 24);
    if (hdr[0] != 0xE9U || chip_id != 0x0009U || app_desc_magic != 0xABCD5432U) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "镜像格式无效");
        return false;
    }

    // 优先使用 4KB 片上 SRAM 写缓冲，减少 esp_flash_write 反复禁 Cache 与 PSRAM 二次拷贝。
    // Prefer a 4KB internal SRAM buffer to avoid PSRAM bounce copies during esp_flash_write.
    const size_t chunk_sz = 4096U;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(chunk_sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool from_psram = false;
    if (!buf) {
        buf = (uint8_t *)hal_psram_alloc(chunk_sz);
        from_psram = true;
    }
    if (!buf) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "内存不足");
        return false;
    }

    esp_ota_handle_t ota_hdl = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_hdl);
    if (err != ESP_OK) {
        if (from_psram) hal_psram_free(buf);
        else free(buf);
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "%s", esp_err_to_name(err));
        return false;
    }

    size_t n;
    size_t total_written = 0;
    while ((n = fread(buf, 1, chunk_sz, fp)) > 0) {
        err = esp_ota_write(ota_hdl, buf, n);
        if (err != ESP_OK) {
            (void)esp_ota_abort(ota_hdl);
            if (from_psram) hal_psram_free(buf);
            else free(buf);
            fclose(fp);
            if (err_buf) snprintf(err_buf, err_cap, "%s", esp_err_to_name(err));
            return false;
        }
        total_written += n;
    }
    bool read_err = (ferror(fp) != 0);
    fclose(fp);
    if (from_psram) hal_psram_free(buf);
    else free(buf);

    if (read_err || total_written != (size_t)fsz) {
        (void)esp_ota_abort(ota_hdl);
        if (err_buf) snprintf(err_buf, err_cap, "固件读取中断");
        return false;
    }

    err = esp_ota_end(ota_hdl);
    if (err != ESP_OK) {
        if (err_buf) snprintf(err_buf, err_cap, "镜像校验失败");
        return false;
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        if (err_buf) snprintf(err_buf, err_cap, "激活分区失败");
        return false;
    }

    hal_storage_unmount();
    ESP_LOGI(TAG, "Offline OTA complete; rebooting into %s", update_part->label);
    esp_restart();
    return true;
}
