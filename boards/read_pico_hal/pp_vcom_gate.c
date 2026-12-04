/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：出厂未标定 VCOM 时的唯一硬件标定拦截页（三位合法值确认后写入 CW32L010 PMU）。
 *
 * English: Factory VCOM calibration gate invoked only if CW32L010 reports unset
 * VCOM at boot; never stores VCOM in ESP32 NVS.
 *
 * 冻结：仅限未标定出厂板拦截使用，写入 CW32L010 PMU 后立即透传 epd_set_vcom 并断高压。
 * Frozen: Factory-only gate when PMU VCOM is unset; writes CW32L010 PMU, never NVS.
 */

#include "pp_board_read_pico.h"

#include <stdio.h>
#include <string.h>

#include "cst836u.h"
#include "e0470_epaper_waveform.h"
#include "epd_highlevel.h"
#include "epdiy.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "read_pico_pmu.h"

static const char *TAG = "vcom_gate";

// 极简内置 5×7 数字/字母点阵，保证即使尚未加载 TTF 也能清晰完成出厂 VCOM 输入标定。
// Minimal built-in 5x7 glyph bitmap so factory VCOM calibration works prior to TTF init.
static void draw_box(uint8_t *fb, int x, int y, int w, int h, uint8_t color) {
    epd_draw_rect((EpdRect){ x, y, w, h }, color, fb);
    epd_draw_rect((EpdRect){ x + 1, y + 1, w - 2, h - 2 }, color, fb);
}

static void draw_7seg_digit(uint8_t *fb, int x, int y, int scale, char ch) {
    static const uint8_t segs[10] = {
        0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F
    };
    if (ch == '-') {
        epd_fill_rect((EpdRect){ x, y + 4 * scale, 4 * scale, scale }, 0x00, fb);
        return;
    }
    if (ch == '.') {
        epd_fill_rect((EpdRect){ x, y + 8 * scale, scale, scale }, 0x00, fb);
        return;
    }
    if (ch < '0' || ch > '9') return;
    uint8_t m = segs[ch - '0'];
    int w = 4 * scale, h = 4 * scale, t = scale;
    if (m & 0x01) epd_fill_rect((EpdRect){ x, y, w, t }, 0x00, fb);
    if (m & 0x02) epd_fill_rect((EpdRect){ x + w - t, y, t, h }, 0x00, fb);
    if (m & 0x04) epd_fill_rect((EpdRect){ x + w - t, y + h, t, h + t }, 0x00, fb);
    if (m & 0x08) epd_fill_rect((EpdRect){ x, y + 2 * h, w, t }, 0x00, fb);
    if (m & 0x10) epd_fill_rect((EpdRect){ x, y + h, t, h + t }, 0x00, fb);
    if (m & 0x20) epd_fill_rect((EpdRect){ x, y, t, h }, 0x00, fb);
    if (m & 0x40) epd_fill_rect((EpdRect){ x, y + h, w, t }, 0x00, fb);
}

static void render_vcom_pad(EpdiyHighlevelState *hl, const char *digits, bool confirm) {
    uint8_t *fb = epd_hl_get_framebuffer(hl);
    epd_hl_set_all_white(hl);

    // 按从左到右三位显示当前输入值（如 "1" -> "-1.--"，"16" -> "-1.6-"，"162" -> "-1.62"）。
    // Display partial input left-aligned (e.g., "1" -> "-1.--", "16" -> "-1.6-", "162" -> "-1.62").
    char disp[16];
    size_t dlen = strlen(digits);
    if (dlen == 0)      snprintf(disp, sizeof(disp), "-.--");
    else if (dlen == 1) snprintf(disp, sizeof(disp), "-%c.--", digits[0]);
    else if (dlen == 2) snprintf(disp, sizeof(disp), "-%c.%c-", digits[0], digits[1]);
    else                snprintf(disp, sizeof(disp), "-%c.%c%c", digits[0], digits[1], digits[2]);

    int sx = 140;
    for (int i = 0; disp[i]; ++i) {
        draw_7seg_digit(fb, sx, 110, 10, disp[i]);
        sx += (disp[i] == '.') ? 30 : 64;
    }

    if (confirm) {
        // 上方大按钮（黑底白框，确认写入） / Top inverted button: Confirm Write
        epd_fill_rect((EpdRect){ 64, 520, 556, 140 }, 0x00, fb);
        draw_box(fb, 72, 528, 540, 124, 0xFF);
        // 居中白色对勾 / Centered white checkmark
        epd_fill_rect((EpdRect){ 298, 592, 16, 32 }, 0xFF, fb);
        epd_fill_rect((EpdRect){ 314, 608, 72, 16 }, 0xFF, fb);
        epd_fill_rect((EpdRect){ 370, 560, 16, 64 }, 0xFF, fb);
        // 下方大按钮（白底黑框，返回重输） / Bottom outline button: Back
        draw_box(fb, 64, 720, 556, 140, 0x00);
        epd_fill_rect((EpdRect){ 290, 782, 104, 16 }, 0x00, fb);
        epd_fill_rect((EpdRect){ 290, 766, 16, 48 }, 0x00, fb);
    } else {
        const char keys[12] = { '1','2','3','4','5','6','7','8','9','-','0','.' };
        for (int i = 0; i < 12; ++i) {
            int col = i % 3, row = i / 3;
            int bx = 48 + col * 200;
            int by = 320 + row * 200;
            draw_box(fb, bx, by, 180, 176, 0x00);
            draw_7seg_digit(fb, bx + 72, by + 48, 8, keys[i]);
        }
    }

    epd_poweron();
    (void)epd_hl_update_screen_full(hl, MODE_GC16, 25);
    epd_poweroff();
}

int16_t pp_vcom_factory_gate(read_pico_handle_t *hw) {
    if (!hw || !hw->touch_ready) {
        ESP_LOGE(TAG, "Factory VCOM unset and touch controller unavailable; cannot calibrate");
        return -1620;
    }
    epd_set_rotation(EPD_ROT_INVERTED_PORTRAIT);
    epd_poweron();
    epd_clear();
    epd_poweroff();

    char digits[4] = { 0 };
    bool confirm = false;
    render_vcom_pad(&hw->hl, digits, false);

    bool was_down = false;
    for (;;) {
        cst836u_touch_t tp = { 0 };
        if (cst836u_read(hw->touch, &tp) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        bool pressed = tp.touched && !was_down;
        was_down = tp.touched;
        if (!pressed) {
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }

        if (confirm) {
            if (tp.x >= 64 && tp.x <= 620 && tp.y >= 520 && tp.y <= 660) {
                int mv = ((digits[0]-'0')*100 + (digits[1]-'0')*10 + (digits[2]-'0')) * 10;
                if (read_pico_pmu_vcom_set(mv) == ESP_OK) {
                    int verify = 0;
                    if (read_pico_pmu_vcom_get(&verify) == ESP_OK && verify == mv) {
                        epd_set_vcom((uint16_t)mv);
                        ESP_LOGI(TAG, "Factory VCOM calibrated to -%d mV", mv);
                        return (int16_t)(-mv);
                    }
                }
                ESP_LOGE(TAG, "PMU VCOM write/verify failed for -%d mV; returning to pad", mv);
                confirm = false;
                digits[0] = '\0';
                render_vcom_pad(&hw->hl, digits, false);
            } else if (tp.x >= 64 && tp.x <= 620 && tp.y >= 720 && tp.y <= 860) {
                confirm = false;
                digits[0] = '\0';
                render_vcom_pad(&hw->hl, digits, false);
            }
            continue;
        }

        if (tp.y >= 320 && tp.y < 1120 && tp.x >= 48 && tp.x < 648) {
            int col = (tp.x - 48) / 200;
            int row = (tp.y - 320) / 200;
            int idx = row * 3 + col;
            size_t len = strlen(digits);
            bool changed = false;
            if (idx == 9) {
                if (len > 0) { digits[len - 1] = '\0'; changed = true; }
            } else if (idx == 11) {
                if (len > 0) { digits[0] = '\0'; changed = true; }
            } else if (idx == 10 && len < 3) {
                digits[len] = '0'; digits[len + 1] = '\0'; changed = true;
            } else if (idx >= 0 && idx <= 8 && len < 3) {
                digits[len] = (char)('1' + idx); digits[len + 1] = '\0'; changed = true;
            }
            if (!changed) continue;
            if (strlen(digits) == 3) {
                int mv = ((digits[0]-'0')*100 + (digits[1]-'0')*10 + (digits[2]-'0')) * 10;
                if (mv >= 500 && mv <= 2500) confirm = true;
                else digits[0] = '\0';
            }
            render_vcom_pad(&hw->hl, digits, confirm);
        }
    }
}
