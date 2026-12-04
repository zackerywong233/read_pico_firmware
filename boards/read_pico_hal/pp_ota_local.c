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

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"

static const char *TAG = "pp_ota";

bool pp_ota_impl_apply(const char *bin_path, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    if (!bin_path || !bin_path[0]) return false;

    // 底层 OTA 低电护航：无法读取电量或未充电且电量 <30%（含 0%）时禁止擦写闪存，防止升级半途掉电变砖。
    // Hardware-level low-battery OTA gate (fail-closed): block flash writes if SOC is unreadable or <30% unplugged.
    hal_pmu_status_t pmu;
    if (!hal_pmu_get_status(&pmu)) {
        if (err_buf) snprintf(err_buf, err_cap, "无法读取电量状态，请接通电源后重试");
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

    // 擦除备用 OTA 分区前先预检文件尺寸与 ESP32 应用头魔数 (0xE9)，防止误刷整包合并镜像或损坏文件。
    // Pre-validate image size and ESP32 app magic (0xE9) before erasing the inactive OTA slot.
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "固件读取失败");
        return false;
    }
    long fsz = ftell(fp);
    if (fsz <= 32L || (uint64_t)fsz > (uint64_t)update_part->size || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "镜像尺寸非法（需单槽 app 固件）");
        return false;
    }
    uint8_t magic = 0;
    if (fread(&magic, 1, 1, fp) != 1 || magic != 0xE9U || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "镜像格式无效");
        return false;
    }

    const size_t chunk_sz = 32768U;
    uint8_t *buf = (uint8_t *)hal_psram_alloc(chunk_sz);
    if (!buf) {
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "内存不足");
        return false;
    }

    esp_ota_handle_t ota_hdl = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_hdl);
    if (err != ESP_OK) {
        hal_psram_free(buf);
        fclose(fp);
        if (err_buf) snprintf(err_buf, err_cap, "%s", esp_err_to_name(err));
        return false;
    }

    size_t n;
    size_t total_read = 0;
    while ((n = fread(buf, 1, chunk_sz, fp)) > 0) {
        err = esp_ota_write(ota_hdl, buf, n);
        if (err != ESP_OK) {
            (void)esp_ota_abort(ota_hdl);
            hal_psram_free(buf);
            fclose(fp);
            if (err_buf) snprintf(err_buf, err_cap, "%s", esp_err_to_name(err));
            return false;
        }
        total_read += n;
    }
    bool io_err = (ferror(fp) != 0) || (total_read != (size_t)fsz);
    fclose(fp);
    hal_psram_free(buf);
    if (io_err) {
        (void)esp_ota_abort(ota_hdl);
        if (err_buf) snprintf(err_buf, err_cap, "固件读取中断，请检查存储卡");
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

    ESP_LOGI(TAG, "Offline OTA complete; rebooting into %s", update_part->label);
    esp_restart();
    return true;
}
