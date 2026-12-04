/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：Read Pico 真机 board_hal 实现：4bpp 四向坐标转换与单帧合并刷屏、SY7636A 实时温补、
 *       每次刷屏结束立即断高压、触控/三键短长按与滑动识别、空闲自动浅睡、深睡禁触控防口袋误触。
 *
 * English: Read Pico ESP-IDF v6.1 board_hal implementation: 4-way 4bpp framebuffer
 * transform & Coalesced Paint commit, SY7636A ambient thermal LUT, immediate HV
 * rail power-off after refresh, touch/key gesture recognizer, idle light-sleep,
 * and pocket-safe deep/soft sleep with CST836U hibernated.
 *
 * 冻结：严守硬件三条红线：不写死 VCOM、刷屏结束立即调用 epd_poweroff()、默认休眠加速度计与蜂鸣器
 *       （仅当用户显式开启自动旋转时按需唤醒 SC7A20H，关闭或休眠即刻断电至 ~0.5 uA）。
 * Frozen: Enforce all three hardware red lines: never hardcode VCOM, call epd_poweroff()
 * right after every frame commit, and keep accelerometer & buzzer powered down by default
 * (wake SC7A20H strictly while opt-in Auto-Rotate is enabled and power down on disable/sleep).
 */

#include "pp_board_read_pico.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cst836u.h"
#include "driver/gpio.h"
#include "e0470_epaper_waveform.h"
#include "epd_highlevel.h"
#include "epdiy.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "read_pico_board.h"
#include "read_pico_epd_timing.h"
#include "read_pico_pmu.h"
#include "read_pico_sd.h"

static const char *TAG = "pp_board";

// 屏下三颗电容键物理感应坐标分界（实测中心 x=80/240/400, y≈1500）
// Physical capacitive chin key strip below the 1216px display area.
#define CAP_KEY_TOP_Y         1300
#define CAP_KEY_PITCH_X       160
#define KEY_HOLD_MS           500
#define TOUCH_DICT_HOLD_MS    420
#define SWIPE_THRESHOLD_PX    64
#define TAP_SLOP_PX           44
#define FAST_TAP_MAX_MS       350
#define TOUCH_ACTIVE_POLL_MS  8
#define TOUCH_IDLE_WAIT_MS    60

RTC_NOINIT_ATTR uint32_t g_pp_boot_guard_magic;
RTC_NOINIT_ATTR uint8_t  g_pp_opening_in_progress;

static read_pico_handle_t        *s_hw          = NULL;
static uint8_t                   *s_canvas_fb   = NULL;
static volatile epd_orientation_t s_orient      = EPD_ORIENT_0_PORTRAIT;
static int16_t                    s_vcom_mv     = -1620;
static int                        s_pclk_mhz    = 18;
static bool                       s_fast_scan_disabled = false;
static int                        s_cached_temp_c      = 25;
static uint64_t                   s_cached_temp_ms     = 0;
static uint64_t                   s_last_pmu_time_ms   = 0;
#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t       s_pm_cpu_lock        = NULL;
static bool                       s_pm_wifi_held       = false;
static bool                       s_pm_msc_held        = false;
#endif
static bool                       s_sd_mounted  = false;
static bool                       s_panel_cleared_since_boot = false;
static bool                       s_boot_anim_washed         = false;
static volatile bool              s_dark_mode   = false;
static volatile bool              s_gray8_mode  = false;
static bool                       s_epd_just_woke = false;
static volatile int16_t           s_tz_offset_min = 480;
static volatile bool              s_auto_rot_on   = false;

static QueueHandle_t              s_input_queue      = NULL;
static TaskHandle_t               s_input_task       = NULL;
static volatile bool              s_input_paused     = false;
static volatile bool              s_input_ack_paused = false;
static volatile uint64_t          s_pwr_wake_guard_ms = 0;
static bool                       s_touch_irq_ready  = false;
static gpio_num_t                 s_touch_irq_gpio   = GPIO_NUM_NC;

static void start_input_subsystem(void);

static inline void board_i2c_lock(void) {
    read_pico_i2c_lock();
}

static inline void board_i2c_unlock(void) {
    read_pico_i2c_unlock();
}

static inline void pm_cpu_lock_acquire(void) {
#if CONFIG_PM_ENABLE
    if (s_pm_cpu_lock) (void)esp_pm_lock_acquire(s_pm_cpu_lock);
#endif
}

static inline void pm_cpu_lock_release(void) {
#if CONFIG_PM_ENABLE
    if (s_pm_cpu_lock) (void)esp_pm_lock_release(s_pm_cpu_lock);
#endif
}

static void pause_input_subsystem(void) {
    s_input_paused = true;
    if (s_touch_irq_ready && s_touch_irq_gpio != GPIO_NUM_NC) {
        (void)gpio_intr_disable(s_touch_irq_gpio);
    }
    if (s_input_task) {
        xTaskNotifyGive(s_input_task);
        for (int i = 0; i < 30 && !s_input_ack_paused; ++i) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
}

typedef struct {
    bool     has_dirty;
    uint16_t x0, y0, x1, y1;
} dirty_accum_t;

static dirty_accum_t s_dirty;

/* ---- PSRAM、时钟与 Crash Guard 接口 / PSRAM, Clock & Crash Guard ---- */

void *hal_psram_alloc(size_t bytes) {
    if (bytes == 0) bytes = 1;
    void *p = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(1, bytes);
    if (!p) {
        ESP_LOGW(TAG, "hal_psram_alloc(%u) failed (free_psram=%u, largest=%u)",
                 (unsigned)bytes,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }
    return p;
}

void hal_psram_free(void *ptr) {
    if (ptr) free(ptr);
}

uint64_t hal_uptime_ms(void) {
    return (uint64_t)(esp_timer_get_time() / 1000LL);
}

void hal_boot_set_opening_flag(bool opening) {
    g_pp_boot_guard_magic    = 0x5049434FU; // "PICO"
    g_pp_opening_in_progress = opening ? 1U : 0U;
}

/* ---- LittleFS 挂载与板级绑定 / LittleFS Mounts & Hardware Binding ---- */

// 当内置 /assets 分区缺失或损坏（如命令行仅刷写了单槽 app 未刷写合并镜像）时，
// 在墨水屏绘制高对比度硬件诊断码（E-01 = /assets 挂载失败，E-02 = /lfs_state 挂载失败），避免静默黑白屏。
// Render a visible 7-segment fault code on the E-Ink panel if LittleFS partitions cannot mount.
static void draw_fault_bar(uint8_t *fb, int x, int y, int w, int h) {
    epd_fill_rect((EpdRect){ x, y, w, h }, 0x00, fb);
}

static void show_partition_mount_fault(int fault_code) {
    if (!s_hw) return;
    epd_set_rotation(EPD_ROT_INVERTED_PORTRAIT);
    uint8_t *fb = epd_hl_get_framebuffer(&s_hw->hl);
    epd_hl_set_all_white(&s_hw->hl);
    epd_draw_rect((EpdRect){ 64, 380, 556, 320 }, 0x00, fb);
    epd_draw_rect((EpdRect){ 68, 384, 548, 312 }, 0x00, fb);
    // "E"
    draw_fault_bar(fb, 180, 480, 72, 16);
    draw_fault_bar(fb, 180, 480, 16, 120);
    draw_fault_bar(fb, 180, 532, 60, 16);
    draw_fault_bar(fb, 180, 584, 72, 16);
    // "-"
    draw_fault_bar(fb, 284, 532, 48, 16);
    // "0"
    draw_fault_bar(fb, 364, 480, 64, 16);
    draw_fault_bar(fb, 364, 584, 64, 16);
    draw_fault_bar(fb, 364, 480, 16, 120);
    draw_fault_bar(fb, 412, 480, 16, 120);
    // "1" or "2"
    if (fault_code == 1) {
        draw_fault_bar(fb, 476, 480, 18, 120);
    } else {
        draw_fault_bar(fb, 456, 480, 64, 16);
        draw_fault_bar(fb, 504, 480, 16, 60);
        draw_fault_bar(fb, 456, 532, 64, 16);
        draw_fault_bar(fb, 456, 532, 16, 68);
        draw_fault_bar(fb, 456, 584, 64, 16);
    }
    read_pico_epd_use_scan(READ_PICO_EPD_SCAN_FULL);
    epd_lcd_set_prefill_lines(32);
    epd_poweron();
    epd_clear();
    (void)epd_hl_update_screen_from_white(&s_hw->hl, MODE_GC16, 25);
    epd_poweroff();
    epd_set_rotation(EPD_ROT_LANDSCAPE);
}

bool pp_board_bind_hardware(read_pico_handle_t *hw, int16_t calibrated_vcom_mv) {
    s_hw      = hw;
    s_vcom_mv = calibrated_vcom_mv;

#if CONFIG_PM_ENABLE
    if (!s_pm_cpu_lock) {
        (void)esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "pp_busy", &s_pm_cpu_lock);
    }
#endif

    if (!hal_display_init(calibrated_vcom_mv)) {
        return false;
    }

    // 1. 挂载只读内置系统资产区 /assets (LittleFS)
    const esp_vfs_littlefs_conf_t assets_conf = {
        .base_path              = "/assets",
        .partition_label        = "assets",
        .format_if_mount_failed = false,
        .read_only              = true,
        .dont_mount             = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&assets_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount /assets LittleFS: %s", esp_err_to_name(err));
        show_partition_mount_fault(1);
        return false;
    }

    // 2. 挂载抗掉电写时复制状态区 /lfs_state (LittleFS COW)
    const esp_vfs_littlefs_conf_t state_conf = {
        .base_path              = "/lfs_state",
        .partition_label        = "lfs_state",
        .format_if_mount_failed = true,
        .read_only              = false,
        .dont_mount             = false,
        .grow_on_mount          = true,
    };
    err = esp_vfs_littlefs_register(&state_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount /lfs_state LittleFS: %s", esp_err_to_name(err));
        show_partition_mount_fault(2);
        return false;
    }

    start_input_subsystem();
    return true;
}

/* ---- 显示旋转、单帧脏区合并提交与 SY7636A 温补 + 下电 ---- */
/* ---- Display Orientation, Coalesced Commit, Thermal LUT & HV Power-Off ---- */

bool hal_display_init(int16_t factory_vcom_mv) {
    s_vcom_mv = factory_vcom_mv;
    s_panel_cleared_since_boot = false;
    s_boot_anim_washed         = false;
    // sync_dirty_to_epdiy_fb 已输出物理 1216×684 坐标，固定 epdiy 为 LANDSCAPE 防止二次旋转越界。
    // sync_dirty_to_epdiy_fb outputs physical 1216x684 coords; lock epdiy to LANDSCAPE to prevent double rotation.
    epd_set_rotation(EPD_ROT_LANDSCAPE);
    if (s_hw && factory_vcom_mv != 0) {
        int abs_mv = factory_vcom_mv < 0 ? -factory_vcom_mv : factory_vcom_mv;
        epd_set_vcom((uint16_t)abs_mv);
    }
    if (!s_canvas_fb) {
        s_canvas_fb = (uint8_t *)hal_psram_alloc(EPD_FB_SIZE_BYTES);
        if (!s_canvas_fb) return false;
        memset(s_canvas_fb, 0xFF, EPD_FB_SIZE_BYTES);
    }
    return true;
}

void hal_display_set_orientation(epd_orientation_t orient) {
    s_orient = orient;
}

epd_orientation_t hal_display_get_orientation(void) {
    return s_orient;
}

void hal_display_set_dark_mode(bool enabled) {
    s_dark_mode = enabled;
}

void hal_display_set_gray8_mode(bool enabled) {
    s_gray8_mode = enabled;
    if (s_hw) {
        epd_hl_waveform(&s_hw->hl, enabled ? &E0470_GRAY8_WAVEFORM : &E0470_WAVEFORM);
    }
}

uint16_t hal_display_width(void) {
    return (s_orient == EPD_ORIENT_90_LANDSCAPE_R || s_orient == EPD_ORIENT_270_LANDSCAPE_L)
        ? EPD_LANDSCAPE_WIDTH : EPD_PORTRAIT_WIDTH;
}

uint16_t hal_display_height(void) {
    return (s_orient == EPD_ORIENT_90_LANDSCAPE_R || s_orient == EPD_ORIENT_270_LANDSCAPE_L)
        ? EPD_LANDSCAPE_HEIGHT : EPD_PORTRAIT_HEIGHT;
}

uint8_t *hal_display_begin_frame(void) {
    s_dirty.has_dirty = false;
    return s_canvas_fb;
}

void hal_display_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (w == 0 || h == 0) return;
    uint16_t cw = hal_display_width();
    uint16_t ch = hal_display_height();
    if (x >= cw || y >= ch) return;
    uint16_t x1 = (x + w > cw) ? cw : (uint16_t)(x + w);
    uint16_t y1 = (y + h > ch) ? ch : (uint16_t)(y + h);

    if (!s_dirty.has_dirty) {
        s_dirty.has_dirty = true;
        s_dirty.x0 = x;
        s_dirty.y0 = y;
        s_dirty.x1 = x1;
        s_dirty.y1 = y1;
    } else {
        if (x < s_dirty.x0)  s_dirty.x0 = x;
        if (y < s_dirty.y0)  s_dirty.y0 = y;
        if (x1 > s_dirty.x1) s_dirty.x1 = x1;
        if (y1 > s_dirty.y1) s_dirty.y1 = y1;
    }
}

// 将逻辑画布 s_canvas_fb 的脏矩形同步至 epdiy 物理 1216×684 缓冲并计算物理脏框。
// Sync the logical dirty rectangle into epdiy's physical 1216x684 front_fb using
// cache-friendly 16x16 tiled transpose (zero RMW on PSRAM) and O(1) dirty rect math.
static EpdRect sync_dirty_to_epdiy_fb(uint8_t *epd_fb) {
    const uint16_t lx0 = s_dirty.x0, ly0 = s_dirty.y0;
    const uint16_t lx1 = s_dirty.x1, ly1 = s_dirty.y1;
    const uint16_t c_stride = (uint16_t)((hal_display_width() + 1U) / 2U);
    const uint16_t p_stride = EPD_LANDSCAPE_WIDTH / 2; // 608 bytes
    const uint8_t  inv      = s_dark_mode ? 0xFFU : 0x00U;
    const uint32_t inv32    = s_dark_mode ? 0xFFFFFFFFU : 0x00000000U;

    if (s_orient == EPD_ORIENT_90_LANDSCAPE_R) {
        // 90° 横屏右握柄恰为面板 1216×684 原生扫描方向，按 32-bit 批量高低半字节交换直推！
        // 90° Right-Grip Landscape matches native 1216x684 scan order -> word-batched nibble swap!
        uint16_t bx0 = lx0 >> 1;
        uint16_t bx1 = (lx1 + 1U) >> 1;
        for (uint16_t y = ly0; y < ly1; ++y) {
            const uint8_t *src = &s_canvas_fb[(size_t)y * c_stride];
            uint8_t       *dst = &epd_fb[(size_t)y * p_stride];
            uint16_t b = bx0;
            while (b + 4U <= bx1) {
                uint32_t w;
                memcpy(&w, src + b, 4);
                w = (((w & 0xF0F0F0F0U) >> 4) | ((w & 0x0F0F0F0FU) << 4)) ^ inv32;
                memcpy(dst + b, &w, 4);
                b += 4U;
            }
            for (; b < bx1; ++b) {
                uint8_t v = src[b];
                dst[b] = (uint8_t)((uint8_t)((v >> 4) | (v << 4)) ^ inv);
            }
        }
        return (EpdRect){ lx0, ly0, lx1 - lx0, ly1 - ly0 };
    }

    if (s_orient == EPD_ORIENT_270_LANDSCAPE_L) {
        // 270° 横屏左握柄：lx=2b(高)->px=1215-2b(奇/高), lx=2b+1(低)->px=1214-2b(偶/低)，
        // 半字节位置完全一致，仅需逆序整字节拷贝，零位运算、零 RMW！
        // 270° Left-Grip Landscape preserves nibble polarity -> pure reverse byte copy!
        const uint16_t bx0 = lx0 >> 1;
        const uint16_t bx1 = (lx1 + 1U) >> 1;
        for (uint16_t ly = ly0; ly < ly1; ++ly) {
            const uint8_t *src = &s_canvas_fb[(size_t)ly * c_stride];
            uint8_t       *dst = &epd_fb[(size_t)(EPD_LANDSCAPE_HEIGHT - 1U - ly) * p_stride];
            for (uint16_t b = bx0; b < bx1; ++b) {
                dst[p_stride - 1U - b] = (uint8_t)(src[b] ^ inv);
            }
        }
        return (EpdRect){
            EPD_LANDSCAPE_WIDTH - lx1,
            EPD_LANDSCAPE_HEIGHT - ly1,
            lx1 - lx0,
            ly1 - ly0
        };
    }

    // 0° / 180° 竖屏：按偶数边界对齐后使用 16×16 分块转置（栈上 128B L1 热缓冲），
    // 消除跨 608B 步长的 PSRAM Cache Miss 与半字节 RMW，整屏旋转提速 ~10x！
    // 0° / 180° Portrait: 16x16 tiled transpose in a 128B stack tile eliminates 608B-strided
    // PSRAM cache misses and nibble read-modify-writes (~10x faster full-screen rotation).
    const uint16_t ax0 = (uint16_t)(lx0 & ~1U);
    const uint16_t ax1 = (uint16_t)((lx1 + 1U) & ~1U);
    const uint16_t ay0 = (uint16_t)(ly0 & ~1U);
    const uint16_t ay1 = (uint16_t)((ly1 + 1U) & ~1U);
    uint8_t tile[16][8];

    if (s_orient == EPD_ORIENT_0_PORTRAIT) {
        for (uint16_t by = ay0; by < ay1; by += 16U) {
            const uint16_t bh = (ay1 - by > 16U) ? 16U : (uint16_t)(ay1 - by);
            const uint16_t nb_y = bh >> 1;
            const uint16_t pb_dst = by >> 1;

            for (uint16_t bx = ax0; bx < ax1; bx += 16U) {
                const uint16_t bw = (ax1 - bx > 16U) ? 16U : (uint16_t)(ax1 - bx);
                const uint16_t nb_x = bw >> 1;
                const uint16_t sb_src = bx >> 1;

                for (uint16_t ty = 0; ty < nb_y; ++ty) {
                    const uint8_t *row0 = &s_canvas_fb[(size_t)(by + (ty << 1)) * c_stride + sb_src];
                    const uint8_t *row1 = row0 + c_stride;
                    for (uint16_t tx = 0; tx < nb_x; ++tx) {
                        uint8_t s0 = (uint8_t)(row0[tx] ^ inv);
                        uint8_t s1 = (uint8_t)(row1[tx] ^ inv);
                        uint16_t r_even = (uint16_t)(bw - 1U - (tx << 1));
                        tile[r_even][ty]     = (uint8_t)((s1 & 0xF0U) | (s0 >> 4));
                        tile[r_even - 1U][ty] = (uint8_t)((uint8_t)(s1 << 4) | (s0 & 0x0FU));
                    }
                }

                const uint16_t py_base = (uint16_t)(EPD_PORTRAIT_WIDTH - bx - bw);
                for (uint16_t r = 0; r < bw; ++r) {
                    memcpy(&epd_fb[(size_t)(py_base + r) * p_stride + pb_dst], tile[r], nb_y);
                }
            }
        }
        return (EpdRect){
            ly0,
            EPD_PORTRAIT_WIDTH - lx1,
            ly1 - ly0,
            lx1 - lx0
        };
    }

    // EPD_ORIENT_180_PORTRAIT_L: px = 1215 - ly, py = lx
    for (uint16_t by = ay0; by < ay1; by += 16U) {
        const uint16_t bh = (ay1 - by > 16U) ? 16U : (uint16_t)(ay1 - by);
        const uint16_t nb_y = bh >> 1;
        const uint16_t pb_dst = (uint16_t)((EPD_LANDSCAPE_WIDTH - (by + bh)) >> 1);

        for (uint16_t bx = ax0; bx < ax1; bx += 16U) {
            const uint16_t bw = (ax1 - bx > 16U) ? 16U : (uint16_t)(ax1 - bx);
            const uint16_t nb_x = bw >> 1;
            const uint16_t sb_src = bx >> 1;

            for (uint16_t ty = 0; ty < nb_y; ++ty) {
                const uint8_t *row0 = &s_canvas_fb[(size_t)(by + (ty << 1)) * c_stride + sb_src];
                const uint8_t *row1 = row0 + c_stride;
                const uint16_t col = (uint16_t)(nb_y - 1U - ty);
                for (uint16_t tx = 0; tx < nb_x; ++tx) {
                    uint8_t s0 = (uint8_t)(row0[tx] ^ inv);
                    uint8_t s1 = (uint8_t)(row1[tx] ^ inv);
                    uint16_t r_even = (uint16_t)(tx << 1);
                    tile[r_even][col]      = (uint8_t)((s0 & 0xF0U) | (s1 >> 4));
                    tile[r_even + 1U][col] = (uint8_t)((uint8_t)(s0 << 4) | (s1 & 0x0FU));
                }
            }

            for (uint16_t r = 0; r < bw; ++r) {
                memcpy(&epd_fb[(size_t)(bx + r) * p_stride + pb_dst], tile[r], nb_y);
            }
        }
    }
    return (EpdRect){
        EPD_PORTRAIT_HEIGHT - ly1,
        lx0,
        ly1 - ly0,
        lx1 - lx0
    };
}

// 按 30 秒窗口缓存 SY7636A 环境温度，减少每帧刷屏 I2C 事务与触控总线竞争。
// Cache SY7636A ambient temperature for 30s to reduce per-frame I2C bus contention.
static int read_ambient_temp_cached_locked(void) {
    uint64_t now = hal_uptime_ms();
    if (s_cached_temp_ms == 0 || now < s_cached_temp_ms || (now - s_cached_temp_ms) >= 30000ULL) {
        int t = (int)epd_ambient_temperature();
        if (t < 0)  t = 0;
        if (t > 50) t = 50;
        s_cached_temp_c  = t;
        s_cached_temp_ms = now ? now : 1ULL;
    }
    return s_cached_temp_c;
}

// 浅睡刚醒时 SY7636A 偶发首次 I2C 未就绪；board_poweron 内部有 rails_on 幂等守卫，重试安全零副作用。
// Retry epd_poweron once right after light-sleep wake (idempotent when rails_on is already true).
static void epd_poweron_safe_locked(void) {
    epd_poweron();
    if (s_epd_just_woke) {
        s_epd_just_woke = false;
        vTaskDelay(pdMS_TO_TICKS(12));
        epd_poweron();
    }
}

void hal_display_commit_frame(epd_refresh_mode_t mode) {
    if (!s_hw || !s_canvas_fb || !s_dirty.has_dirty) return;

    epd_set_rotation(EPD_ROT_LANDSCAPE);
    const bool cold_first_frame = !s_panel_cleared_since_boot;
    // 整屏 GC16 与冷启首帧优先采用 48 相直流平衡 E0470_FULL_WAVEFORM，消除裁剪表连续白底 +6 相偏置导致的静置泛黑与透字；
    // 开启 8 灰阶速刷档时保持 30 相 E0470_GRAY8_WAVEFORM，局部 DU / GL16 保持裁剪快刷表 E0470_WAVEFORM。
    // Route full GC16 & cold-boot frames through the 48-phase DC-balanced E0470_FULL_WAVEFORM (unless 8-gray fast mode is on)
    // to eliminate white-background DC drift darkening and ghost bleed while keeping DU/GL16 fast.
    const bool use_full_dc_wf = (!s_gray8_mode && (cold_first_frame || mode == EPD_REFRESH_FULL_GC16));
    epd_hl_waveform(&s_hw->hl,
                    s_gray8_mode ? &E0470_GRAY8_WAVEFORM
                                 : (use_full_dc_wf ? &E0470_FULL_WAVEFORM : &E0470_WAVEFORM));

    if (cold_first_frame || mode == EPD_REFRESH_FULL_GC16) {
        s_dirty.x0 = 0;
        s_dirty.y0 = 0;
        s_dirty.x1 = hal_display_width();
        s_dirty.y1 = hal_display_height();
    }

    uint8_t *epd_fb = epd_hl_get_framebuffer(&s_hw->hl);
    EpdRect phys_area = sync_dirty_to_epdiy_fb(epd_fb);

    // 纯黑白快速 DU 启用已验证的 FAST 扫描（10us/行 + prefill=64）；灰阶与冷启清屏保持 FULL 90Hz 扫描。
    // Use verified FAST scan (10us/line, prefill=64) for crisp binary DU; keep FULL 90Hz scan for GC16/GL16.
    const bool use_fast_scan = (!cold_first_frame && mode == EPD_REFRESH_FAST_DU && !s_fast_scan_disabled);
    read_pico_epd_use_scan(use_fast_scan ? READ_PICO_EPD_SCAN_FAST : READ_PICO_EPD_SCAN_FULL);
    epd_lcd_set_prefill_lines(use_fast_scan ? 64 : 32);

    // SY7636A 底层单次 I2C 传输已内置短锁，此处无需外层长锁以免阻塞触控/电源键轮询。
    // SY7636A protects each I2C transfer internally; avoid outer locking across delays so touch stays live.
    pm_cpu_lock_acquire();
    epd_poweron_safe_locked();
    board_i2c_lock();
    int temp_c = read_ambient_temp_cached_locked();
    board_i2c_unlock();

    enum EpdDrawError err = EPD_DRAW_SUCCESS;
    if (cold_first_frame) {
        s_panel_cleared_since_boot = true;
        epd_clear();
        err = epd_hl_update_screen_from_white(&s_hw->hl, MODE_GC16, temp_c);
    } else if (mode == EPD_REFRESH_FULL_GC16) {
        err = epd_hl_update_screen_full(&s_hw->hl, MODE_GC16, temp_c);
    } else if (mode == EPD_REFRESH_PARTIAL_GC16) {
        err = epd_hl_update_area_full(&s_hw->hl, MODE_GL16, temp_c, phys_area);
    } else {
        err = epd_hl_update_area(&s_hw->hl, MODE_DU, temp_c, phys_area);
    }

    // 欠载安全回退：先关闭 FAST 扫描或降频至 12MHz 并重刷干净白底基准。
    // Line-queue underrun guard: disable FAST scan or drop pclk to safe 12MHz and restore clean baseline.
    if (err & EPD_DRAW_EMPTY_LINE_QUEUE) {
        if (use_fast_scan) {
            s_fast_scan_disabled = true;
            read_pico_epd_use_scan(READ_PICO_EPD_SCAN_FULL);
            epd_lcd_set_prefill_lines(32);
            // epd_hl_update_area 欠载返回前已把 front_fb 回写到 back_fb；必须走全像素区域重刷，
            // 否则再次差分重绘会因前后缓冲一致而被跳过，导致局部文字空白缺失！
            // epd_hl_update_area already copied front_fb to back_fb before returning underrun;
            // force full-pixel area GC16 so recovery is never skipped as a zero-diff no-op.
            (void)epd_hl_update_area_full(&s_hw->hl, MODE_GC16, temp_c, phys_area);
            ESP_LOGW(TAG, "EPD FAST scan underrun recovered, locked to FULL scan");
        } else if (s_pclk_mhz > 12) {
            s_pclk_mhz = 12;
            read_pico_epd_set_pclk(12);
            epd_clear();
            (void)epd_hl_update_screen_from_white(&s_hw->hl, MODE_GC16, temp_c);
            ESP_LOGW(TAG, "EPD underrun recovered, pclk locked to 12 MHz");
        }
    }

    pm_cpu_lock_release();
    // 红线 2：每次刷屏完成后立即拉低 SY7636A 高压供电（且 500ms 放电等待期不持全局 I2C 锁）！
    // Hardware Red Line 2: Power off SY7636A HV rails right after scan without holding I2C lock during 500ms hold!
    epd_poweroff();
    s_dirty.has_dirty = false;
}

void hal_display_commit_wake_hint(void) {
    if (!s_hw || !s_canvas_fb || !s_dirty.has_dirty) return;

    epd_set_rotation(EPD_ROT_LANDSCAPE);
    const bool cold_wake = !s_panel_cleared_since_boot;
    // 冷启局部全像素 GC16 会按面板 32px 物理列对齐驱动，先将逻辑脏区沿物理 X 轴扩齐至 32px 边界再同步，
    // 防止深色模式下未同步的 32px 对齐边带刷出残留白条。
    // Cold full-area GC16 aligns physical X to 32px; expand dirty bounds along the physical-X axis first
    // so synced pixels match the active dark-mode inversion across the full 32px-aligned band.
    if (cold_wake) {
        if (s_orient == EPD_ORIENT_0_PORTRAIT || s_orient == EPD_ORIENT_180_PORTRAIT_L) {
            uint16_t max_h = hal_display_height();
            s_dirty.y0 = (uint16_t)(s_dirty.y0 & ~31U);
            uint16_t aligned_y1 = (uint16_t)((s_dirty.y1 + 31U) & ~31U);
            s_dirty.y1 = (aligned_y1 > max_h) ? max_h : aligned_y1;
        } else {
            uint16_t max_w = hal_display_width();
            s_dirty.x0 = (uint16_t)(s_dirty.x0 & ~31U);
            uint16_t aligned_x1 = (uint16_t)((s_dirty.x1 + 31U) & ~31U);
            s_dirty.x1 = (aligned_x1 > max_w) ? max_w : aligned_x1;
        }
    }
    epd_hl_waveform(&s_hw->hl, s_gray8_mode ? &E0470_GRAY8_WAVEFORM : &E0470_WAVEFORM);
    uint8_t *epd_fb = epd_hl_get_framebuffer(&s_hw->hl);
    EpdRect phys_area = sync_dirty_to_epdiy_fb(epd_fb);

    const bool use_fast_scan = (!cold_wake && !s_fast_scan_disabled);
    read_pico_epd_use_scan(use_fast_scan ? READ_PICO_EPD_SCAN_FAST : READ_PICO_EPD_SCAN_FULL);
    epd_lcd_set_prefill_lines(use_fast_scan ? 64 : 32);
    pm_cpu_lock_acquire();
    epd_poweron_safe_locked();
    board_i2c_lock();
    int temp_c = read_ambient_temp_cached_locked();
    board_i2c_unlock();

    // 仅刷局部唤醒提示，不置位 s_panel_cleared_since_boot，确保紧随其后的正文页仍走完整清屏 GC16。
    // 冷启唤醒时 back_fb 默认全白而屏幕底部可能残留黑底休眠条，需对该局部区做全像素 GC16 才能把黑底彻底擦白。
    // Fast partial DU on warm light-sleep wake (back_fb matches screen); full-pixel area GC16 on cold wake
    // so white-bg wake badge cleanly erases any underlying dark sleep badge while keeping cold clear intact.
    enum EpdDrawError err = cold_wake
        ? epd_hl_update_area_full(&s_hw->hl, MODE_GC16, temp_c, phys_area)
        : epd_hl_update_area(&s_hw->hl, MODE_DU, temp_c, phys_area);
    if ((err & EPD_DRAW_EMPTY_LINE_QUEUE) && use_fast_scan) {
        s_fast_scan_disabled = true;
        read_pico_epd_use_scan(READ_PICO_EPD_SCAN_FULL);
        epd_lcd_set_prefill_lines(32);
        (void)epd_hl_update_area_full(&s_hw->hl, MODE_GC16, temp_c, phys_area);
    }
    pm_cpu_lock_release();
    epd_poweroff();
    s_dirty.has_dirty = false;
}

void hal_display_commit_boot_anim_frame(void) {
    if (!s_hw || !s_canvas_fb || !s_dirty.has_dirty) return;

    epd_set_rotation(EPD_ROT_LANDSCAPE);
    const bool cold_wash = (!s_panel_cleared_since_boot && !s_boot_anim_washed);
    uint8_t *epd_fb = epd_hl_get_framebuffer(&s_hw->hl);
    EpdRect phys_area = sync_dirty_to_epdiy_fb(epd_fb);

    // 冷启首帧卡片先走局部全像素 GC16（不消耗 s_panel_cleared_since_boot），彻底洗净关机前残留画面；
    // 后续帧再使用 E0470_FOLLOW_WAVEFORM（8 帧短 DU，FAST 扫描 ~56ms/帧）在干净卡片底上叠出墨韵过渡，
    // 结束后恢复默认/8灰阶波形并立即断高压。
    // On cold boot, run a full-pixel local GC16 wash on Frame 1 to cleanly erase any prior screen content
    // without consuming s_panel_cleared_since_boot; subsequent frames use 8-frame follow DU (~56ms/frame),
    // then restore active waveform and power off HV rails.
    const bool use_fast_scan = (!cold_wash && !s_fast_scan_disabled);
    epd_hl_waveform(&s_hw->hl,
                    cold_wash
                        ? (s_gray8_mode ? &E0470_GRAY8_WAVEFORM : &E0470_WAVEFORM)
                        : &E0470_FOLLOW_WAVEFORM);
    read_pico_epd_use_scan(use_fast_scan ? READ_PICO_EPD_SCAN_FAST : READ_PICO_EPD_SCAN_FULL);
    epd_lcd_set_prefill_lines(use_fast_scan ? 64 : 32);

    pm_cpu_lock_acquire();
    epd_poweron_safe_locked();
    board_i2c_lock();
    int temp_c = read_ambient_temp_cached_locked();
    board_i2c_unlock();

    if (cold_wash) {
        s_boot_anim_washed = true;
        (void)epd_hl_update_area_full(&s_hw->hl, MODE_GC16, temp_c, phys_area);
    } else {
        enum EpdDrawError err = epd_hl_update_area(&s_hw->hl, MODE_DU, temp_c, phys_area);
        if ((err & EPD_DRAW_EMPTY_LINE_QUEUE) && use_fast_scan) {
            s_fast_scan_disabled = true;
            read_pico_epd_use_scan(READ_PICO_EPD_SCAN_FULL);
            epd_lcd_set_prefill_lines(32);
            epd_hl_waveform(&s_hw->hl, s_gray8_mode ? &E0470_GRAY8_WAVEFORM : &E0470_WAVEFORM);
            (void)epd_hl_update_area_full(&s_hw->hl, MODE_GC16, temp_c, phys_area);
        }
    }
    epd_hl_waveform(&s_hw->hl, s_gray8_mode ? &E0470_GRAY8_WAVEFORM : &E0470_WAVEFORM);

    pm_cpu_lock_release();
    epd_poweroff();
    s_dirty.has_dirty = false;
}

/* ---- 触控、电容三键与右侧实体电源键统一事件采集 ---- */
/* ---- Unified Touch, Capacitive Chin Keys & Physical Power Key Polling ---- */

static void map_raw_touch_to_logical(uint16_t tx, uint16_t ty, uint16_t *out_lx, uint16_t *out_ly) {
    int lx = tx, ly = ty;
    if (tx >= EPD_PORTRAIT_WIDTH)  tx = EPD_PORTRAIT_WIDTH - 1;
    if (ty >= EPD_PORTRAIT_HEIGHT) ty = EPD_PORTRAIT_HEIGHT - 1;

    switch (s_orient) {
        case EPD_ORIENT_0_PORTRAIT:
            lx = tx;
            ly = ty;
            break;
        case EPD_ORIENT_90_LANDSCAPE_R:
            lx = ty;
            ly = (EPD_PORTRAIT_WIDTH - 1) - tx;
            break;
        case EPD_ORIENT_180_PORTRAIT_L:
            lx = (EPD_PORTRAIT_WIDTH - 1) - tx;
            ly = (EPD_PORTRAIT_HEIGHT - 1) - ty;
            break;
        case EPD_ORIENT_270_LANDSCAPE_L:
            lx = (EPD_PORTRAIT_HEIGHT - 1) - ty;
            ly = tx;
            break;
    }
    *out_lx = (uint16_t)(lx < 0 ? 0 : lx);
    *out_ly = (uint16_t)(ly < 0 ? 0 : ly);
}

static uint8_t hit_chin_cap_key(uint16_t raw_x, uint16_t raw_y) {
    if (raw_y < CAP_KEY_TOP_Y) return HAL_KEY_NONE;
    int idx = (int)raw_x / CAP_KEY_PITCH_X;
    if (idx == 0) return HAL_KEY_1;
    if (idx == 1) return HAL_KEY_2;
    if (idx == 2) return HAL_KEY_3;
    return HAL_KEY_NONE;
}

static void IRAM_ATTR touch_int_isr_handler(void *arg) {
    (void)arg;
    if (!s_input_task || s_input_paused) return;
    BaseType_t hp_woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_input_task, &hp_woken);
    if (hp_woken) {
        portYIELD_FROM_ISR();
    }
}

static bool is_high_priority_evt(const hal_input_event_t *evt) {
    return evt && ((evt->type == INPUT_EVT_KEY_SHORT && evt->key_id == HAL_KEY_POWER) ||
                   evt->type == INPUT_EVT_KEY_LONG ||
                   evt->type == INPUT_EVT_TOUCH_LONG ||
                   evt->type == INPUT_EVT_USB_UNPLUGGED ||
                   evt->type == INPUT_EVT_USB_PLUGGED);
}

static bool push_input_event(const hal_input_event_t *evt) {
    if (!s_input_queue || !evt) return false;
    hal_input_event_t existing = { 0 };
    if (xQueuePeek(s_input_queue, &existing, 0) == pdTRUE) {
        // 保护队列中尚未消费的电源键/长按逃生/USB 拔线事件不被普通轻触覆盖（电源键与 USB 拔线允许抢占）。
        // Preserve pending Power-key, Long-press, or USB-unplug events against normal tap overwrite;
        // Power-key and USB-unplug events may preempt queued events.
        if (is_high_priority_evt(&existing) &&
            evt->key_id != HAL_KEY_POWER &&
            evt->type != INPUT_EVT_USB_UNPLUGGED) {
            return false;
        }
    }
    (void)xQueueOverwrite(s_input_queue, evt);
    return true;
}

static void take_pmu_power_events_locked(bool *out_short, bool *out_long) {
    *out_short = false;
    *out_long  = false;
    for (int i = 0; i < PMU_EVENT_FIFO_DEPTH; ++i) {
        if (read_pico_pmu_poll() != ESP_OK) break;
        const pmu_snapshot_t *snap = read_pico_pmu_get();
        if (!snap || !snap->event_ok || snap->pending_events == 0) break;
        uint8_t  type = snap->event.type;
        uint16_t id   = snap->event.event_id;
        if (type == PMU_EVT_KEY_SHORT) {
            *out_short = true;
        } else if (type == PMU_EVT_KEY_LONG) {
            *out_long = true;
        }
        if (id == 0) break;
        if (read_pico_pmu_event_ack(id) != ESP_OK) break;
    }
}

static void input_monitor_task(void *arg) {
    (void)arg;
    bool     s_down            = false;
    uint8_t  s_down_key        = HAL_KEY_NONE;
    uint16_t s_start_raw_x     = 0;
    uint16_t s_start_raw_y     = 0;
    uint16_t s_last_raw_x      = 0;
    uint16_t s_last_raw_y      = 0;
    uint64_t s_down_since_ms   = 0;
    bool     s_long_emitted    = false;
    uint8_t  s_release_streak   = 0;
    uint64_t s_key_lockout_ms   = 0;
    uint64_t s_touch_lockout_ms = 0;
    uint64_t s_last_release_ms  = 0;
    uint64_t s_last_pmu_ms     = 0;
    bool     s_lift_consumed   = true;
    uint16_t s_lift_last_x     = 0;
    uint16_t s_lift_last_y     = 0;
    uint8_t  s_lift_last_id    = 0xFFU;
    bool     s_msc_ever_mounted   = false;
    bool     s_msc_unplug_sent    = false;
    uint64_t s_msc_unmount_since  = 0;

    for (;;) {
        if (s_input_paused || !s_hw) {
            s_down             = false;
            s_release_streak   = 0;
            s_lift_consumed    = true;
            s_input_ack_paused = true;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        s_input_ack_paused = false;

        // 手指按下追踪期 8ms 高速采样；静止期通过 GPIO43 INT 中断 <1ms 零延迟唤醒，仅每 60ms 巡检电源键。
        // Track active touch at 8ms; while idle, wake in <1ms on GPIO43 INT and poll Power key every 60ms.
        uint32_t wait_ms = s_down ? TOUCH_ACTIVE_POLL_MS : (s_touch_irq_ready ? TOUCH_IDLE_WAIT_MS : 15U);
        uint32_t notif = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
        if (s_input_paused) {
            s_input_ack_paused = true;
            continue;
        }

        bool woke_by_irq = (notif > 0U);
        uint64_t now = hal_uptime_ms();

        // 0. USB U 盘模式拔线/主机安全弹出检测：挂载后持续脱机 >=600ms 时自动上报 USB_UNPLUGGED。
        // Detect host eject or cable unplug during TinyUSB MSC (>=600ms after mounting) and emit USB_UNPLUGGED.
        if (pp_msc_impl_active()) {
            if (pp_msc_impl_is_mounted()) {
                s_msc_ever_mounted  = true;
                s_msc_unplug_sent   = false;
                s_msc_unmount_since = 0;
            } else if (s_msc_ever_mounted && !s_msc_unplug_sent) {
                if (s_msc_unmount_since == 0) {
                    s_msc_unmount_since = now;
                } else if (now >= s_msc_unmount_since && (now - s_msc_unmount_since) >= 600ULL) {
                    hal_input_event_t ue = { 0 };
                    ue.type = INPUT_EVT_USB_UNPLUGGED;
                    if (push_input_event(&ue)) {
                        s_msc_unplug_sent = true;
                    }
                }
            }
        } else {
            s_msc_ever_mounted  = false;
            s_msc_unplug_sent   = false;
            s_msc_unmount_since = 0;
        }

        // 1. 轮询右侧边框中部实体电源键短按/长按事件（开机前 1.5s 防抖忽略烧录残留）
        if (s_hw->pmu_ready && now > 1500ULL && (now - s_last_pmu_ms >= 60ULL)) {
            s_last_pmu_ms = now;
            bool pwr_short = false, pwr_long = false;
            board_i2c_lock();
            if (!s_input_paused) {
                take_pmu_power_events_locked(&pwr_short, &pwr_long);
            }
            board_i2c_unlock();
            if (s_input_paused) {
                s_input_ack_paused = true;
                continue;
            }
            // 刚从浅睡唤醒 800ms 内屏蔽松手残留短按/长按，避免长按唤醒松手瞬间再次锁屏或关机。
            // Ignore residual KEY_SHORT / KEY_LONG within 800ms after light-sleep wake to prevent instant re-sleep/poweroff.
            if ((pwr_short || pwr_long) && now < s_pwr_wake_guard_ms) {
                pwr_short = false;
                pwr_long  = false;
            }
            if (pwr_long || pwr_short) {
                hal_input_event_t pe = { 0 };
                pe.type   = pwr_long ? INPUT_EVT_KEY_LONG : INPUT_EVT_KEY_SHORT;
                pe.key_id = HAL_KEY_POWER;
                push_input_event(&pe);
            }
        }

        // 2. 读取 CST836U 电容触控与屏下三键（空闲且无 INT 信号时零 I2C 访问，触控瞬间即刻读点）
        if (!s_hw->touch_ready || !s_hw->touch) continue;
        bool need_read = s_down || woke_by_irq || !s_touch_irq_ready || cst836u_int_asserted(s_hw->touch);
        if (!need_read) continue;

        cst836u_touch_t tp = { 0 };
        board_i2c_lock();
        esp_err_t terr = s_input_paused ? ESP_ERR_INVALID_STATE : cst836u_read(s_hw->touch, &tp);
        board_i2c_unlock();
        if (s_input_paused) {
            s_input_ack_paused = true;
            continue;
        }
        if (terr != ESP_OK) continue;

        if (tp.touched) {
            s_release_streak = 0;
            s_lift_consumed  = false;
            if (!s_down) {
                uint8_t cand_key = hit_chin_cap_key(tp.x, tp.y);
                // 长按触发后的回弹锁定期屏蔽抬指毛刺（电容键 260ms、屏幕长按查词 350ms），不影响正常短按翻页。
                // Block capacitive lift bounce after long-press (260ms chin keys, 350ms touch) without slowing taps.
                if (cand_key != HAL_KEY_NONE && now < s_key_lockout_ms) {
                    // 等待电容键长按回弹锁定期结束
                } else if (cand_key == HAL_KEY_NONE && now < s_touch_lockout_ms) {
                    // 等待屏幕长按查词抬指回弹锁定期结束
                } else {
                    s_down          = true;
                    s_down_key      = cand_key;
                    s_start_raw_x   = tp.x;
                    s_start_raw_y   = tp.y;
                    s_last_raw_x    = tp.x;
                    s_last_raw_y    = tp.y;
                    s_down_since_ms = now;
                    s_long_emitted  = false;
                }
            } else {
                s_last_raw_x = tp.x;
                s_last_raw_y = tp.y;
                if (!s_long_emitted) {
                    if (s_down_key != HAL_KEY_NONE) {
                        if (hit_chin_cap_key(tp.x, tp.y) != s_down_key) {
                            s_long_emitted = true; // 滑出电容键区取消长按
                        } else if (now - s_down_since_ms >= KEY_HOLD_MS) {
                            s_long_emitted   = true;
                            s_key_lockout_ms = now + 260ULL;
                            hal_input_event_t ev = { 0 };
                            ev.type   = INPUT_EVT_KEY_LONG;
                            ev.key_id = s_down_key;
                            push_input_event(&ev);
                        }
                    } else if (tp.y < EPD_PORTRAIT_HEIGHT) {
                        int dx = abs((int)tp.x - (int)s_start_raw_x);
                        int dy = abs((int)tp.y - (int)s_start_raw_y);
                        if (dx <= TAP_SLOP_PX && dy <= TAP_SLOP_PX &&
                            now - s_down_since_ms >= TOUCH_DICT_HOLD_MS) {
                            s_long_emitted     = true;
                            s_touch_lockout_ms = now + 350ULL;
                            hal_input_event_t ev = { 0 };
                            ev.type = INPUT_EVT_TOUCH_LONG;
                            map_raw_touch_to_logical(s_start_raw_x, s_start_raw_y, &ev.x, &ev.y);
                            push_input_event(&ev);
                        }
                    }
                }
            }
        } else if (s_down) {
            // 长按已触发后（刷屏高压耦合易致 CST836U 单帧掉点）需连续 4 帧（~32ms）稳定抬指才结单；
            // 普通持续按住 >=120ms 维持 2 帧防掉点；短快点零延迟立即上报！
            // Require 4 clean release frames (~32ms) after long-press to survive EPD HV coupling glitches;
            // keep 2-frame drop filter for >=120ms holds and zero-latency commit for short taps.
            s_release_streak++;
            uint64_t hold_dur = (now >= s_down_since_ms) ? (now - s_down_since_ms) : 0ULL;
            if (s_long_emitted && s_release_streak < 4U) {
                continue;
            }
            if (!s_long_emitted && hold_dur >= 120ULL && s_release_streak < 2U) {
                continue;
            }
            s_down            = false;
            s_release_streak  = 0;
            s_last_release_ms = now;
            s_lift_consumed   = true;
            s_lift_last_x     = tp.x ? tp.x : s_last_raw_x;
            s_lift_last_y     = tp.y ? tp.y : s_last_raw_y;
            s_lift_last_id    = tp.points[0].id;

            if (s_long_emitted) {
                if (s_down_key != HAL_KEY_NONE) {
                    s_key_lockout_ms = now + 260ULL;
                } else {
                    s_touch_lockout_ms = now + 350ULL;
                }
            } else if (s_down_key != HAL_KEY_NONE) {
                hal_input_event_t ev = { 0 };
                ev.type   = INPUT_EVT_KEY_SHORT;
                ev.key_id = s_down_key;
                push_input_event(&ev);
            } else if (s_start_raw_y < EPD_PORTRAIT_HEIGHT) {
                uint16_t lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
                map_raw_touch_to_logical(s_start_raw_x, s_start_raw_y, &lx0, &ly0);
                map_raw_touch_to_logical(s_last_raw_x, s_last_raw_y, &lx1, &ly1);
                int dx = (int)lx1 - (int)lx0;
                int dy = (int)ly1 - (int)ly0;
                hal_input_event_t ev = { 0 };
                if (abs(dx) >= SWIPE_THRESHOLD_PX && abs(dx) > abs(dy)) {
                    ev.type = (dx < 0) ? INPUT_EVT_TOUCH_SWIPE_L : INPUT_EVT_TOUCH_SWIPE_R;
                    ev.x    = lx1;
                    ev.y    = ly1;
                    push_input_event(&ev);
                } else if ((abs(dx) <= TAP_SLOP_PX && abs(dy) <= TAP_SLOP_PX) ||
                           hold_dur <= FAST_TAP_MAX_MS) {
                    // 消除 29..63px 吞点死区：短快点未达滑动阈值一律按落点坐标识别为有效点击。
                    // Eliminate tap/swipe dead zone: short touches below swipe threshold count as taps.
                    ev.type = INPUT_EVT_TOUCH_TAP;
                    ev.x    = lx0;
                    ev.y    = ly0;
                    push_input_event(&ev);
                }
            }
        } else if (woke_by_irq &&
                   tp.points[0].event == 1 &&
                   tp.points[0].id <= 1 &&
                   (tp.x != 0 || tp.y != 0) &&
                   (now - s_last_release_ms) >= 80ULL &&
                   (!s_lift_consumed || tp.x != s_lift_last_x || tp.y != s_lift_last_y || tp.points[0].id != s_lift_last_id)) {
            // 极快轻触补录：若手指在首帧 I2C 读取完成前已抬起（event==1），直接按抬手点合成有效点击/按键；
            // 严格去重已消费的锁存抬手坐标，防止刷屏高压耦合毛刺在 TP_INT 上反复伪造幽灵点击。
            // Ultra-fast tap recovery with latched-lift deduplication to prevent HV-coupled ghost taps.
            s_last_release_ms = now;
            s_lift_consumed   = true;
            s_lift_last_x     = tp.x;
            s_lift_last_y     = tp.y;
            s_lift_last_id    = tp.points[0].id;
            uint8_t cand_key = hit_chin_cap_key(tp.x, tp.y);
            if (cand_key != HAL_KEY_NONE) {
                if (now >= s_key_lockout_ms) {
                    hal_input_event_t ev = { 0 };
                    ev.type   = INPUT_EVT_KEY_SHORT;
                    ev.key_id = cand_key;
                    push_input_event(&ev);
                }
            } else if (tp.y < EPD_PORTRAIT_HEIGHT) {
                if (now >= s_touch_lockout_ms) {
                    hal_input_event_t ev = { 0 };
                    ev.type = INPUT_EVT_TOUCH_TAP;
                    map_raw_touch_to_logical(tp.x, tp.y, &ev.x, &ev.y);
                    push_input_event(&ev);
                }
            }
        }
    }
}

static void start_input_subsystem(void) {
    if (!s_input_queue) {
        s_input_queue = xQueueCreate(1, sizeof(hal_input_event_t));
    }
    // 即使触控芯片异常，只要 PMU 就绪仍需拉起输入监控任务，保障实体电源键休眠/关机不失效。
    // Start input_monitor_task whenever either touch or PMU is ready so the physical Power key always works.
    if (!s_hw || (!s_hw->touch_ready && !s_hw->pmu_ready)) return;

    if (s_hw->touch_ready && s_hw->touch) {
        // 冷启动显式启用动态报点模式（0xFE00），防止模组自动进低频扫描导致首次轻触漏点。
        // Explicitly enable dynamic report mode (0xFE00) at cold boot to prevent missed first taps.
        board_i2c_lock();
        (void)cst836u_set_mode(s_hw->touch, CST836U_MODE_NORMAL);
        board_i2c_unlock();
    }

    if (!s_input_task) {
        (void)xTaskCreate(input_monitor_task, "pp_input", 3072, NULL, 6, &s_input_task);
    }

    if (s_hw->touch_ready && s_hw->touch) {
        s_touch_irq_gpio = cst836u_int_gpio(s_hw->touch);
        if (s_touch_irq_gpio != GPIO_NUM_NC && !s_touch_irq_ready) {
            (void)gpio_set_intr_type(s_touch_irq_gpio, GPIO_INTR_NEGEDGE);
            esp_err_t isr_err = gpio_install_isr_service(0);
            if (isr_err == ESP_OK || isr_err == ESP_ERR_INVALID_STATE) {
                if (gpio_isr_handler_add(s_touch_irq_gpio, touch_int_isr_handler, NULL) == ESP_OK) {
                    (void)gpio_intr_enable(s_touch_irq_gpio);
                    s_touch_irq_ready = true;
                    ESP_LOGI(TAG, "CST836U INT IRQ enabled on GPIO%d", (int)s_touch_irq_gpio);
                }
            }
        }
    }
}

bool hal_input_wait_event(hal_input_event_t *out_evt, uint32_t timeout_ms) {
    if (!out_evt) return false;
    memset(out_evt, 0, sizeof(*out_evt));
    if (!s_input_queue) {
        vTaskDelay(pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms : 50));
        return false;
    }
    return xQueueReceive(s_input_queue, out_evt, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

/* ---- 存储、USB U盘、无线管理台与离线 OTA 桥接 ---- */
/* ---- Storage, USB MSC, On-Demand Portal & Offline OTA Bridges ---- */

const char *hal_assets_root(void) { return "/assets"; }
const char *hal_state_root(void)  { return "/lfs_state"; }
const char *hal_sdcard_root(void) { return "/sdcard"; }

bool hal_storage_mount(const char *mount_point) {
    (void)mount_point;
    if (pp_msc_impl_active()) return false;
    board_i2c_lock();
    bool sd_present = read_pico_sd_present();
    board_i2c_unlock();
    if (!sd_present) {
        s_sd_mounted = false;
        return false;
    }

    // 大容量 FAT32 卡首次扫描空闲簇可能超过 1 秒，给予最高 5 秒渐进等待并在就绪/失败时立即退出。
    // Large FAT32 cards may take >1s in f_getfree when FSInfo is dirty; wait up to 5s and exit early.
    board_i2c_lock();
    esp_err_t err = read_pico_sd_start_probe();
    board_i2c_unlock();
    for (int i = 0; i < 200 && err == ESP_ERR_NOT_FINISHED; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
        read_pico_sd_info_t info = { 0 };
        board_i2c_lock();
        err = read_pico_sd_get_info(&info);
        board_i2c_unlock();
        if (err == ESP_OK && info.mounted) {
            s_sd_mounted = true;
            return true;
        }
    }
    read_pico_sd_info_t info = { 0 };
    board_i2c_lock();
    err = read_pico_sd_get_info(&info);
    board_i2c_unlock();
    if (err == ESP_OK && info.mounted) {
        s_sd_mounted = true;
        return true;
    }
    if (!info.needs_format) {
        board_i2c_lock();
        esp_err_t remount_err = read_pico_sd_remount();
        board_i2c_unlock();
        if (remount_err == ESP_ERR_NOT_FINISHED) {
            for (int i = 0; i < 120; ++i) {
                vTaskDelay(pdMS_TO_TICKS(25));
                board_i2c_lock();
                err = read_pico_sd_get_info(&info);
                board_i2c_unlock();
                if (err == ESP_OK && info.mounted) {
                    s_sd_mounted = true;
                    return true;
                }
                if (err != ESP_ERR_NOT_FINISHED) {
                    break;
                }
            }
        }
    }
    s_sd_mounted = false;
    return false;
}

void hal_storage_unmount(void) {
    // 若后台 SD 探测尚未结束，循环退避等待脱离 ESP_ERR_NOT_FINISHED 再卸载，防止休眠/断电磁盘竞态。
    // Retry read_pico_sd_sync() while async probe reports ESP_ERR_NOT_FINISHED to prevent sleep/cutoff races.
    for (int attempt = 0; attempt < 40; ++attempt) {
        board_i2c_lock();
        esp_err_t err = read_pico_sd_sync();
        board_i2c_unlock();
        if (err != ESP_ERR_NOT_FINISHED) break;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    s_sd_mounted = false;
}

bool hal_storage_is_mounted(void) {
    if (pp_msc_impl_active()) return false;
    static uint64_t s_last_cd_check_ms = 0;
    uint64_t now = hal_uptime_ms();
    if (s_sd_mounted && s_last_cd_check_ms != 0 && (now - s_last_cd_check_ms) < 500ULL) {
        return true;
    }
    s_last_cd_check_ms = now;
    read_pico_sd_info_t info = { 0 };
    // read_pico_sd_get_info 会经 I2C 读 FCA9555 SD_CD，必须持 I2C 锁避免与触控轮询并发撞线。
    // read_pico_sd_get_info reads FCA9555 SD_CD over I2C; hold board_i2c_lock() to avoid bus contention.
    board_i2c_lock();
    esp_err_t err = read_pico_sd_get_info(&info);
    board_i2c_unlock();
    if (err == ESP_OK && info.mounted) {
        s_sd_mounted = true;
        return true;
    }
    s_sd_mounted = false;
    return false;
}

uint32_t hal_storage_free_mb(void) {
    if (!hal_storage_is_mounted()) return 0;
    uint64_t total_bytes = 0, free_bytes = 0;
    if (esp_vfs_fat_info("/sdcard", &total_bytes, &free_bytes) == ESP_OK) {
        return (uint32_t)(free_bytes / (1024ULL * 1024ULL));
    }
    read_pico_sd_info_t info = { 0 };
    board_i2c_lock();
    esp_err_t err = read_pico_sd_get_info(&info);
    board_i2c_unlock();
    if (err == ESP_OK && info.mounted) {
        return (uint32_t)(info.free_bytes / (1024ULL * 1024ULL));
    }
    return 0;
}

bool hal_usb_msc_start(void) {
    if (pp_msc_impl_start()) {
#if CONFIG_PM_ENABLE
        if (!s_pm_msc_held) {
            pm_cpu_lock_acquire();
            s_pm_msc_held = true;
        }
#endif
        s_sd_mounted = false;
        return true;
    }
    // 启动失败时 pp_msc_impl_start 可能已先卸载本地 FATFS，立即重挂恢复 TF 卡可读态。
    // If MSC start fails after local unmount, immediately remount /sdcard so local reading keeps working.
    s_sd_mounted = false;
    (void)hal_storage_mount("/sdcard");
    return false;
}
void hal_usb_msc_stop(void) {
    pp_msc_impl_stop();
#if CONFIG_PM_ENABLE
    if (s_pm_msc_held) {
        pm_cpu_lock_release();
        s_pm_msc_held = false;
    }
#endif
    (void)hal_storage_mount("/sdcard");
}

bool hal_wifi_portal_start(char *out_ssid, size_t ssid_cap,
                           char *out_pwd, size_t pwd_cap,
                           char *out_url, size_t url_cap,
                           bool *out_is_sta) {
    if (pp_portal_impl_start(out_ssid, ssid_cap, out_pwd, pwd_cap, out_url, url_cap, out_is_sta)) {
#if CONFIG_PM_ENABLE
        if (!s_pm_wifi_held) {
            pm_cpu_lock_acquire();
            s_pm_wifi_held = true;
        }
#endif
        return true;
    }
    return false;
}

bool hal_wifi_portal_poll(uint32_t *out_idle_remain_sec, char *out_status, size_t status_cap) {
    return pp_portal_impl_poll(out_idle_remain_sec, out_status, status_cap);
}

void hal_wifi_portal_stop(void) {
    pp_portal_impl_stop();
#if CONFIG_PM_ENABLE
    if (s_pm_wifi_held) {
        pm_cpu_lock_release();
        s_pm_wifi_held = false;
    }
#endif
}

void hal_wifi_portal_set_pin_required(bool required) {
    pp_portal_impl_set_pin_required(required);
}

bool hal_wifi_portal_get_pin(char *out_pin, size_t cap) {
    return pp_portal_impl_get_pin(out_pin, cap);
}

bool hal_ota_apply_local_file(const char *bin_path, char *err_buf, size_t err_cap) {
    return pp_ota_impl_apply(bin_path, err_buf, err_cap);
}

/* ---- PMU 状态读取、防包内误触深睡与安全断电 ---- */
/* ---- PMU Telemetry, Pocket-Safe Deep/Soft Sleep & Power Cutoff ---- */

bool hal_pmu_get_status(hal_pmu_status_t *out_status) {
    if (!out_status) return false;
    memset(out_status, 0, sizeof(*out_status));
    out_status->vcom_mv        = s_vcom_mv;
    out_status->ambient_temp_c = (int8_t)s_cached_temp_c;

    if (!s_hw || !s_hw->pmu_ready) {
        out_status->battery_percent = 100;
        out_status->battery_mv      = 4100;
        return false;
    }

    uint64_t now = hal_uptime_ms();
    board_i2c_lock();
    esp_err_t poll_err = read_pico_pmu_poll();
    // 定期（每 5 秒或唤醒后首次）主动拉取 CW32L010 RTC 时间，防止时钟与 ORD-1 日期冻结。
    // Periodically fetch fresh CW32L010 RTC time (>=5s or post-wake) so clock & ORD-1 dates advance live.
    if (s_last_pmu_time_ms == 0 || now < s_last_pmu_time_ms || (now - s_last_pmu_time_ms) >= 5000ULL) {
        if (read_pico_pmu_cmd(PMU_CMD_TIME_GET, NULL, 0) == ESP_OK) {
            s_last_pmu_time_ms = now ? now : 1ULL;
        }
    }
    const pmu_snapshot_t *snap = read_pico_pmu_get();
    pmu_snapshot_t snap_copy = { 0 };
    bool have_snap = (snap != NULL && snap->present);
    if (have_snap) snap_copy = *snap;
    board_i2c_unlock();
    if (!have_snap) return false;
    snap = &snap_copy;

    uint16_t bmv = 0;
    if (snap->status_ok && (snap->flags & PMU_STATUS_BATTERY_VALID) && snap->battery_mv > 0) {
        bmv = snap->battery_mv;
    } else if ((snap->qb_flags & 0x01U) && snap->qb_mv > 0) {
        bmv = snap->qb_mv;
    } else {
        bmv = snap->battery_mv ? snap->battery_mv : snap->qb_mv;
    }

    uint16_t permille = 0xFFFFU;
    if (snap->status_ok && (snap->flags & PMU_STATUS_BATTERY_VALID) && snap->soc_permille <= 1000U) {
        permille = snap->soc_permille;
    } else if ((snap->qb_flags & 0x02U) && snap->qb_soc <= 1000U) {
        permille = snap->qb_soc;
    } else if (snap->soc_permille > 0U && snap->soc_permille <= 1000U) {
        permille = snap->soc_permille;
    } else if (snap->qb_soc > 0U && snap->qb_soc <= 1000U) {
        permille = snap->qb_soc;
    }

    // 若 PMU 轮询失败且既无有效 SOC 也无有效电压，绝不伪造 100% 满电，直接返回 false 交由上层保守处理。
    // If PMU poll failed and neither valid SOC nor voltage is available, return false instead of faking 100%.
    if (permille > 1000U && bmv == 0U) {
        if (poll_err != ESP_OK) {
            ESP_LOGW(TAG, "PMU poll failed with no battery telemetry: %s", esp_err_to_name(poll_err));
        }
        return false;
    }

    uint8_t pct = 0U;
    if (permille <= 1000U) {
        uint32_t rounded = ((uint32_t)permille + 5U) / 10U;
        pct = (uint8_t)(rounded > 100U ? 100U : rounded);
    } else if (bmv >= 4150U) {
        pct = 100U;
    } else if (bmv >= 3300U) {
        // 3300..4150 mV 线性映射到 5..100%，与临界低电区平滑衔接。
        // Map 3300..4150 mV smoothly to 5..100% so there is no artificial floor jump at 3300 mV.
        pct = (uint8_t)(5U + (((uint32_t)(bmv - 3300U) * 95U) / 850U));
    } else if (bmv >= 3150U) {
        // 3150..3299 mV 映射到 2..4%，确保低电保护与 OTA <30% 门禁可靠触发。
        // Map 3150..3299 mV to 2..4% so low-battery cutoff and OTA <30% guards remain armed.
        pct = (uint8_t)(2U + (((uint32_t)(bmv - 3150U) * 3U) / 150U));
    } else if (bmv > 3050U) {
        pct = 1U;
    } else {
        pct = 0U;
    }

    out_status->battery_percent = pct;
    out_status->battery_mv      = bmv;
    out_status->is_charging     = (snap->charge_state == PMU_CHARGE_CHARGING ||
                                   snap->charge_state == PMU_CHARGE_FULL_INFERRED ||
                                   snap->qb_charge == PMU_CHARGE_CHARGING ||
                                   snap->qb_charge == PMU_CHARGE_FULL_INFERRED ||
                                   (snap->flags & PMU_STATUS_CHARGING_ACTIVE) != 0U ||
                                   (snap->qb_flags & 0x04U) != 0U);

    if (snap->time_ok && snap->unix_sec >= 946684800U) {
        int16_t tz = s_tz_offset_min;
        if (tz < -720 || tz > 840) tz = 480;
        time_t local_sec = (time_t)snap->unix_sec + (time_t)tz * 60;
        struct tm tmv;
        if (gmtime_r(&local_sec, &tmv)) {
            out_status->year   = (uint16_t)(tmv.tm_year + 1900);
            out_status->month  = (uint8_t)(tmv.tm_mon + 1);
            out_status->day    = (uint8_t)tmv.tm_mday;
            out_status->hour   = (uint8_t)tmv.tm_hour;
            out_status->minute = (uint8_t)tmv.tm_min;
        }
    }
    return true;
}

void hal_pmu_set_timezone(int16_t tz_offset_min) {
    if (tz_offset_min < -720) tz_offset_min = -720;
    if (tz_offset_min > 840)  tz_offset_min = 840;
    s_tz_offset_min = tz_offset_min;
}

int16_t hal_pmu_get_timezone(void) {
    return s_tz_offset_min;
}

bool hal_pmu_set_time(uint64_t unix_sec, int16_t tz_offset_min) {
    // 仅接受 2020-01-01 .. 2099-12-31 合法 UTC 时间戳，防止异常值写坏 CW32L010 RTC。
    // Accept only valid 2020..2099 UTC timestamps to protect the CW32L010 RTC.
    if (unix_sec < 1577836800ULL || unix_sec > 4102444800ULL) return false;
    hal_pmu_set_timezone(tz_offset_min);
    if (!s_hw || !s_hw->pmu_ready) return false;
    board_i2c_lock();
    esp_err_t err = read_pico_pmu_time_sync((uint32_t)unix_sec);
    if (err == ESP_OK) {
        (void)read_pico_pmu_refresh();
    }
    board_i2c_unlock();
    return err == ESP_OK;
}

bool hal_pmu_set_charge_led(bool enabled) {
    if (!s_hw || !s_hw->pmu_ready) return false;
    const uint8_t payload[1] = { enabled ? 1U : 0U };
    board_i2c_lock();
    esp_err_t err = read_pico_pmu_cmd(PMU_CMD_CONFIG_SET_CHARGE_LED, payload, sizeof(payload));
    board_i2c_unlock();
    return err == ESP_OK;
}

static void wait_power_key_released(int timeout_ms) {
    int64_t t0 = esp_timer_get_time() / 1000;
    while ((esp_timer_get_time() / 1000 - t0) < timeout_ms) {
        bool released = false;
        board_i2c_lock();
        read_pico_pmu_drain_events();
        if (read_pico_pmu_poll() == ESP_OK && (read_pico_pmu_get()->key_state & 0x01U) == 0) {
            released = true;
        }
        board_i2c_unlock();
        read_pico_clear_ioe_int();
        if (released) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static bool request_pmu_soft_sleep_cutoff(void) {
    if (!s_hw || !s_hw->pmu_ready) return false;
    // 若检测到 USB 外部供电/正在充电，跳过 CW32 SOFT_SLEEP 直接回退浅睡，防止 CW32 卡在软睡状态拒绝 I2C。
    // Skip CW32 SOFT_SLEEP while USB power/charging is present so PMU stays responsive in Light Sleep.
    board_i2c_lock();
    bool usb_powered = false;
    if (read_pico_pmu_poll() == ESP_OK) {
        const pmu_snapshot_t *snap = read_pico_pmu_get();
        if (snap && (snap->charge_state == PMU_CHARGE_CHARGING ||
                     snap->charge_state == PMU_CHARGE_FULL_INFERRED ||
                     (snap->flags & (PMU_STATUS_CHARGING_ACTIVE | PMU_STATUS_CHARGE_PIN_HIGH)) != 0U)) {
            usb_powered = true;
        }
    }
    board_i2c_unlock();
    if (usb_powered) {
        ESP_LOGI(TAG, "USB/charging active; bypassing CW32 SOFT_SLEEP and falling back to Light Sleep");
        return false;
    }

    (void)read_pico_ioe_sleep(true);
    board_i2c_lock();
    esp_err_t slp_ack = read_pico_pmu_report_sleep();
    board_i2c_unlock();
    if (slp_ack == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(4000)); // 等待 CW32L010 拉低 EN 断电 / Wait for PMU EN cut
    }
    // 若连接了 USB 供电导致 PMU 保持供电未拉低 EN，恢复 IOE 并显式回报 HOST_READY 将 PMU 拉回 RUNNING 态。
    // If EN stayed high, restore IOE and report HOST_READY so CW32 exits SOFT_SLEEP back to RUNNING.
    (void)read_pico_ioe_wake();
    board_i2c_lock();
    (void)read_pico_pmu_report_ready();
    (void)read_pico_pmu_refresh();
    board_i2c_unlock();
    return false;
}

void hal_pmu_enter_sleep_ex(hal_sleep_mode_t mode, uint32_t hybrid_timeout_sec) {
    if (!s_hw) return;

    // 0. 暂停后台触控采集任务与 GPIO43 中断并等待确认落稳，确保深睡/浅睡切换期间 I2C 零并发竞争。
    // Pause background touch task & disable GPIO43 IRQ with handshake so I2C stays quiet across sleep transitions.
    pause_input_subsystem();

    // 1. 彻底关闭高压轨、卸载 SD 卡并停掉加速度计。
    epd_poweroff();
    board_i2c_lock();
    if (s_hw->sensor) read_pico_sensor_sleep(s_hw->sensor);

    // 2. 将 CST836U 电容触控芯片置入 DEEPSLEEP (Hibernate)，彻底杜绝放入口袋/背包误触唤醒！
    //    Put CST836U into DEEPSLEEP (~10uA) so capacitive keys/screen CANNOT wake in a pocket!
    if (s_hw->touch) {
        esp_err_t terr = cst836u_set_mode(s_hw->touch, CST836U_MODE_DEEPSLEEP);
        if (terr != ESP_OK) {
            ESP_LOGW(TAG, "CST836U deepsleep warn: %s", esp_err_to_name(terr));
        }
    }
    board_i2c_unlock();
    hal_storage_unmount();

    wait_power_key_released(600);

    // 3. 深度关机模式：优先请求 CW32L010 进入 SOFT_SLEEP（0 耗电断电，USB 供电时自动回退浅睡）。
    if (mode == HAL_SLEEP_MODE_DEEP) {
        (void)request_pmu_soft_sleep_cutoff();
    }

    // 4. 快速睡眠 / 两级阶梯休眠 / USB 回退：配置 FCA9555 IOE_INT (CW_INT 实体电源键) 为唯一外部唤醒源。
    esp_err_t ioe_err = read_pico_ioe_sleep(false);
    if (ioe_err != ESP_OK) {
        ESP_LOGW(TAG, "IOE sleep warn: %s", esp_err_to_name(ioe_err));
    }
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << READ_PICO_IOE_INT_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    read_pico_clear_ioe_int();
    gpio_wakeup_enable((gpio_num_t)READ_PICO_IOE_INT_GPIO, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();

    bool     hybrid_armed = (mode == HAL_SLEEP_MODE_HYBRID && hybrid_timeout_sec > 0U && s_hw->pmu_ready);
    int64_t  deadline_us  = hybrid_armed ? (esp_timer_get_time() + (int64_t)hybrid_timeout_sec * 1000000LL) : 0;
    int      reject_streak = 0;

    for (;;) {
        // 进轻睡前必须先排空 CW32 FIFO 再清 FCA9555 IOE_INT，并在清完后复核 pending_events==0：
        // 否则若 CW_INT 仍因未确认事件保持低电平，read_pico_clear_ioe_int() 会把低电平锁存为新基准，
        // 导致后续按下实体电源键时 CW_INT 无跳变、FCA9555 永不触发唤醒！
        // Drain CW32 FIFO before clearing FCA9555 IOE_INT and verify pending_events == 0 afterward:
        // clearing IOE_INT while CW_INT is held low latches LOW as the new baseline, deadlocking future key wakeups.
        if (s_hw->pmu_ready) {
            bool pre_wake = false;
            uint8_t pending_left = 0;
            board_i2c_lock();
            pre_wake = read_pico_pmu_take_key_wakeup();
            if (!pre_wake && read_pico_pmu_poll() == ESP_OK) {
                const pmu_snapshot_t *snap = read_pico_pmu_get();
                if (snap) pending_left = snap->pending_events;
            }
            board_i2c_unlock();
            if (pre_wake) {
                break;
            }
            if (pending_left > 0) {
                vTaskDelay(pdMS_TO_TICKS(15));
                continue;
            }
        }
        read_pico_clear_ioe_int();
        if (s_hw->pmu_ready) {
            bool post_wake = false;
            uint8_t post_pending = 0;
            board_i2c_lock();
            if (read_pico_pmu_poll() == ESP_OK) {
                const pmu_snapshot_t *snap = read_pico_pmu_get();
                if (snap) post_pending = snap->pending_events;
            }
            if (post_pending > 0) {
                post_wake = read_pico_pmu_take_key_wakeup();
            }
            board_i2c_unlock();
            if (post_wake) {
                break;
            }
            if (post_pending > 0) {
                continue;
            }
        }

        // 若处于两级阶梯休眠且到达深睡阈值，自动转入 CW32L010 零功耗断电。
        // In HYBRID mode, auto-transition to CW32L010 zero-power cutoff once the fast-wake window expires.
        if (hybrid_armed) {
            int64_t rem_us = deadline_us - esp_timer_get_time();
            if (rem_us <= 0) {
                gpio_wakeup_disable((gpio_num_t)READ_PICO_IOE_INT_GPIO);
                (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
                (void)read_pico_ioe_wake();
                ESP_LOGI(TAG, "Hybrid sleep window expired (%us); requesting CW32 SOFT_SLEEP",
                         (unsigned)hybrid_timeout_sec);
                (void)request_pmu_soft_sleep_cutoff();
                // 若连接 USB 未断电，取消阶梯定时器继续等待实体电源键唤醒。
                hybrid_armed = false;
                (void)read_pico_ioe_sleep(false);
                gpio_wakeup_enable((gpio_num_t)READ_PICO_IOE_INT_GPIO, GPIO_INTR_LOW_LEVEL);
                continue;
            }
            (void)esp_sleep_enable_timer_wakeup((uint64_t)rem_us);
        }

        // 防 IOE_INT 异常卡低导致 ESP_ERR_SLEEP_REJECT 死循环空转耗电：连续拒绝后切低频轮询 PMU。
        // Guard against stuck-low IOE_INT causing ESP_ERR_SLEEP_REJECT busy-spin; fall back to low-rate PMU poll.
        if (reject_streak >= 3) {
            vTaskDelay(pdMS_TO_TICKS(150));
            bool wake_hit = false;
            board_i2c_lock();
            wake_hit = read_pico_pmu_take_key_wakeup();
            board_i2c_unlock();
            if (wake_hit) {
                break;
            }
            if (gpio_get_level((gpio_num_t)READ_PICO_IOE_INT_GPIO) != 0) {
                reject_streak = 0;
            }
            continue;
        }

        esp_err_t slp_err = esp_light_sleep_start();
        read_pico_clear_ioe_int();
        if (slp_err != ESP_OK) {
            reject_streak++;
            ESP_LOGW(TAG, "Light sleep rejected (%s), IOE_INT=%d streak=%d",
                     esp_err_to_name(slp_err),
                     gpio_get_level((gpio_num_t)READ_PICO_IOE_INT_GPIO),
                     reject_streak);
            bool wake_hit = false;
            board_i2c_lock();
            wake_hit = read_pico_pmu_take_key_wakeup();
            board_i2c_unlock();
            if (wake_hit) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        reject_streak = 0;
        bool wake_hit = false;
        board_i2c_lock();
        wake_hit = read_pico_pmu_take_key_wakeup();
        board_i2c_unlock();
        if (wake_hit) {
            break;
        }
    }

    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    gpio_wakeup_disable((gpio_num_t)READ_PICO_IOE_INT_GPIO);
    (void)read_pico_ioe_wake();
    s_epd_just_woke    = true;
    s_last_pmu_time_ms = 0; // 浅睡唤醒后首次查询立即刷新 CW32L010 RTC / Force immediate RTC sync post-wake
    hal_pmu_set_wake_led(true);
    // 等待唤醒电源键松开（覆盖 CW32 1500ms 短按上限）并排空抬手事件，同时开启 800ms 唤醒保护窗，
    // 防止用户按住 0.6~1.4s 唤醒松手时产生真实 KEY_SHORT 立刻再次触发锁屏。
    // Wait up to 1600ms for wake key release and arm an 800ms post-wake guard against instant re-sleep.
    wait_power_key_released(1600);
    s_pwr_wake_guard_ms = hal_uptime_ms() + 800ULL;
    board_i2c_lock();
    if (s_hw->touch) {
        // 唤醒后最多 3 次退避重试恢复 CST836U，防止刚醒 I2C 瞬态未就绪导致触控失灵。
        // Retry CST836U wake up to 3 times with 20ms backoff to handle post-sleep I2C settle.
        for (int attempt = 0; attempt < 3; ++attempt) {
            esp_err_t werr = cst836u_wake(s_hw->touch);
            if (werr == ESP_OK) break;
            ESP_LOGW(TAG, "CST836U wake retry %d: %s", attempt + 1, esp_err_to_name(werr));
            board_i2c_unlock();
            vTaskDelay(pdMS_TO_TICKS(20));
            board_i2c_lock();
        }
    }
    read_pico_pmu_drain_events();
    if (s_auto_rot_on && s_hw->sensor_ready && s_hw->sensor) {
        read_pico_sensor_wake(s_hw->sensor);
    }
    board_i2c_unlock();

    if (s_input_queue) {
        xQueueReset(s_input_queue);
    }
    s_input_ack_paused = false;
    s_input_paused     = false;
    if (s_touch_irq_ready && s_touch_irq_gpio != GPIO_NUM_NC) {
        (void)gpio_intr_enable(s_touch_irq_gpio);
    }
    if (s_input_task) {
        xTaskNotifyGive(s_input_task);
    }
    (void)hal_storage_mount("/sdcard");

    // 注入一次电源键唤醒事件给主状态机，确保浅睡返回后单按即退出 PP_VIEW_SLEEP、重绘正文并熄灭唤醒白灯！
    // Enqueue a synthetic Power-key wake event so pp_app immediately exits PP_VIEW_SLEEP, repaints, and clears the wake LED!
    hal_input_event_t wake_evt = { 0 };
    wake_evt.type   = INPUT_EVT_KEY_SHORT;
    wake_evt.key_id = HAL_KEY_POWER;
    push_input_event(&wake_evt);
}

void hal_pmu_enter_deep_sleep(void) {
    hal_pmu_enter_sleep_ex(HAL_SLEEP_MODE_DEEP, 0U);
}

void hal_pmu_power_off(void) {
    // 彻底关机前先安全关闭可能活跃的 Wi-Fi 传书与 TinyUSB MSC，防止卸载 TF 卡或深睡时损坏文件系统。
    // Stop any active Wi-Fi portal and TinyUSB MSC before unmounting SD or cutting power rails.
    hal_wifi_portal_stop();
    if (pp_msc_impl_active()) {
        hal_usb_msc_stop();
    }
    pause_input_subsystem();
    epd_poweroff();
    board_i2c_lock();
    if (s_hw && s_hw->sensor) {
        read_pico_sensor_sleep(s_hw->sensor);
    }
    if (s_hw && s_hw->touch) {
        (void)cst836u_set_mode(s_hw->touch, CST836U_MODE_DEEPSLEEP);
    }
    board_i2c_unlock();
    hal_storage_unmount();
    (void)read_pico_ioe_sleep(true);
    if (s_hw && s_hw->pmu_ready) {
        board_i2c_lock();
        (void)read_pico_pmu_power_off();
        board_i2c_unlock();
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    esp_deep_sleep_start();
}

void hal_pmu_set_wake_led(bool active) {
    if (!s_hw || !s_hw->pmu_ready) return;
    board_i2c_lock();
    if (active) {
        const uint8_t payload[4] = { 2, 180, 60, 0 }; // WHITE(2), brightness=180, fade=60ms
        (void)read_pico_pmu_cmd(PMU_CMD_LED_SET, payload, sizeof(payload));
    } else {
        (void)read_pico_pmu_cmd(PMU_CMD_LED_OVERRIDE_CLEAR, NULL, 0);
    }
    board_i2c_unlock();
}

void hal_sensor_set_auto_rotate(bool enabled) {
    s_auto_rot_on = enabled;
    if (!s_hw || !s_hw->sensor_ready || !s_hw->sensor) return;
    board_i2c_lock();
    if (enabled) {
        read_pico_sensor_wake(s_hw->sensor);
    } else {
        read_pico_sensor_sleep(s_hw->sensor);
    }
    board_i2c_unlock();
}

bool hal_sensor_poll_orientation(epd_orientation_t *out_orient) {
    if (!out_orient || !s_auto_rot_on || !s_hw || !s_hw->sensor_ready || !s_hw->sensor) return false;
    sc7a20h_sample_t sample;
    board_i2c_lock();
    esp_err_t err = read_pico_accel_read(s_hw->sensor, &sample);
    board_i2c_unlock();
    if (err != ESP_OK) return false;

    int ax = sample.x_mg < 0 ? -sample.x_mg : sample.x_mg;
    int ay = sample.y_mg < 0 ? -sample.y_mg : sample.y_mg;
    int az = sample.z_mg < 0 ? -sample.z_mg : sample.z_mg;
    // 平放桌面（|Z| >= 820 mg）或倾斜角度不明确时保持当前朝向不抖动。
    // Ignore flat-on-table poses (|Z| >= 820 mg) or ambiguous tilts to prevent orientation jitter.
    if (az >= 820) return false;
    if (!((ax > 450 || ay > 450) && (ax * 10 > ay * 13 || ay * 10 > ax * 13))) return false;

    if (ax > ay) {
        *out_orient = (sample.x_mg >= 0) ? EPD_ORIENT_0_PORTRAIT : EPD_ORIENT_180_PORTRAIT_L;
    } else {
        *out_orient = (sample.y_mg < 0) ? EPD_ORIENT_90_LANDSCAPE_R : EPD_ORIENT_270_LANDSCAPE_L;
    }
    return true;
}
