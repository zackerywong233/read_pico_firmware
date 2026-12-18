/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：墨简 (PicoPure) 宿主机（macOS / Linux）模拟器后端：
 *       100% 复用 picopure_core 源码，支持可选 SDL2 桌面实时交互窗口（键鼠映射三键/触控/长按）
 *       以及零第三方依赖的 CLI 无头脚本渲染与 PGM 灰阶帧导出模式。
 *
 * English: macOS / Linux host simulator backend for PicoPure sharing 100% of
 * picopure_core, supporting both an interactive SDL2 desktop window and a
 * zero-dependency headless CLI script / PGM frame export runner.
 *
 * 冻结：宿主机模拟层严格通过 board_hal.h 与核心层交互，不得侵入 picopure_core 内部状态。
 * Frozen: Interact with picopure_core strictly via board_hal.h.
 */

#define _POSIX_C_SOURCE 200809L

#include "board_hal.h"
#include "pp_app.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef PP_USE_SDL2
#include <SDL.h>
#endif

/* ---- 模拟器全局状态 / Simulator State ---- */

static uint8_t           s_fb[EPD_FB_SIZE_BYTES];
static epd_orientation_t s_orient       = EPD_ORIENT_0_PORTRAIT;
static int16_t           s_vcom_mv      = -1620;
static bool              s_has_dirty    = false;
static bool              s_boot_washed  = false;
static bool              s_dark_mode    = false;
static bool              s_gray8_mode   = false;
static uint16_t          s_dx0, s_dy0, s_dx1, s_dy1;
static uint32_t          s_commit_count = 0;

static char s_assets_dir[256] = "./assets";
static char s_state_dir[256]  = "./host_sim/sim_state";
static char s_sdcard_dir[256] = "./host_sim/sim_sdcard";
static char s_dump_dir[256]   = "";
static bool s_sd_mounted      = true;
static bool s_no_sd_forced    = false;
static bool s_safe_mode       = false;

static int      s_battery_pct         = 86;
static bool     s_usb_msc_on          = false;
static bool     s_portal_on           = false;
static uint64_t s_portal_last_ms      = 0;
static uint64_t s_sim_clock_offset_ms = 0;

// 脚本指令队列（无头模式自动化验证用）
// Scripted command queue for headless automated smoke/UI runs.
#define MAX_SCRIPT_STEPS 128
typedef enum {
    STEP_NONE = 0,
    STEP_TAP,
    STEP_HOLD,
    STEP_SWIPE_L,
    STEP_SWIPE_R,
    STEP_KEY,
    STEP_WAIT_MS,
    STEP_BATTERY,
    STEP_DUMP,
    STEP_QUIT,
} script_op_t;

typedef struct {
    script_op_t        op;
    int                a, b;
    input_event_type_t evt_type;
    uint8_t            key_id;
    char               arg[128];
} script_step_t;

static script_step_t s_steps[MAX_SCRIPT_STEPS];
static int           s_step_cnt = 0;
static int           s_step_idx = 0;
static bool          s_headless = true;

#ifdef PP_USE_SDL2
static SDL_Window   *s_win       = NULL;
static SDL_Renderer *s_ren       = NULL;
static SDL_Texture  *s_tex       = NULL;
static uint32_t      s_argb[EPD_LANDSCAPE_WIDTH * EPD_PORTRAIT_HEIGHT];
static int           s_tex_w     = 0;
static int           s_tex_h     = 0;
static float         s_win_scale = 0.65f;
static bool          s_mouse_down  = false;
static int           s_mdown_x = 0, s_mdown_y = 0;
static uint64_t      s_mdown_ms    = 0;
static bool          s_mhold_fired = false;
static bool          s_kdown[5]       = {false};
static uint64_t      s_kdown_ms[5]    = {0};
static bool          s_khold_fired[5] = {false};
#endif

/* ---- 目录与导出辅助 / Directory & Frame Export Helpers ---- */

static void ensure_dir_p(const char *path) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static bool save_frame_pgm(const char *path) {
    uint16_t w = hal_display_width();
    uint16_t h = hal_display_height();
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    fprintf(fp, "P5\n%u %u\n255\n", (unsigned)w, (unsigned)h);
    uint16_t stride = (uint16_t)((w + 1U) / 2U);
    uint8_t row[EPD_LANDSCAPE_WIDTH];
    for (uint16_t y = 0; y < h; ++y) {
        const uint8_t *src = s_fb + (size_t)y * stride;
        for (uint16_t x = 0; x + 1 < w; x += 2) {
            uint8_t b = (uint8_t)(src[x >> 1] ^ (s_dark_mode ? 0xFFU : 0x00U));
            row[x]     = (uint8_t)((b >> 4) * 17U);
            row[x + 1] = (uint8_t)((b & 0x0FU) * 17U);
        }
        fwrite(row, 1, w, fp);
    }
    fclose(fp);
    return true;
}

#ifdef PP_USE_SDL2
static void sdl_present_eink(epd_refresh_mode_t mode) {
    if (!s_ren) return;
    uint16_t w = hal_display_width();
    uint16_t h = hal_display_height();
    if (!s_tex || s_tex_w != w || s_tex_h != h) {
        if (s_tex) SDL_DestroyTexture(s_tex);
        s_tex = SDL_CreateTexture(s_ren, SDL_PIXELFORMAT_ARGB8888,
                                  SDL_TEXTUREACCESS_STREAMING, w, h);
        s_tex_w = w;
        s_tex_h = h;
        SDL_SetWindowSize(s_win, (int)(w * s_win_scale), (int)(h * s_win_scale));
    }
    if (mode == EPD_REFRESH_FULL_GC16) {
        SDL_SetRenderDrawColor(s_ren, 32, 32, 30, 255);
        SDL_RenderClear(s_ren);
        SDL_RenderPresent(s_ren);
        SDL_Delay(45);
    }
    uint16_t stride = (uint16_t)((w + 1U) / 2U);
    for (uint16_t y = 0; y < h; ++y) {
        const uint8_t *src = s_fb + (size_t)y * stride;
        uint32_t *dst = s_argb + (size_t)y * w;
        for (uint16_t x = 0; x < w; ++x) {
            uint8_t raw = (uint8_t)(src[x >> 1] ^ (s_dark_mode ? 0xFFU : 0x00U));
            uint8_t v4 = (x & 1U) ? (raw & 0x0FU) : (raw >> 4);
            uint8_t r = (uint8_t)(25 + (v4 * (245 - 25)) / 15);
            uint8_t g = (uint8_t)(25 + (v4 * (242 - 25)) / 15);
            uint8_t b = (uint8_t)(24 + (v4 * (234 - 24)) / 15);
            dst[x] = 0xFF000000U | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
    SDL_UpdateTexture(s_tex, NULL, s_argb, (int)(w * sizeof(uint32_t)));
    SDL_RenderClear(s_ren);
    SDL_RenderCopy(s_ren, s_tex, NULL, NULL);
    SDL_RenderPresent(s_ren);
}
#endif

/* ---- 1. 显示与脏矩形合并接口 / Display & Coalesced Paint ---- */

bool hal_display_init(int16_t factory_vcom_mv) {
    s_vcom_mv = factory_vcom_mv;
    memset(s_fb, 0xFF, sizeof(s_fb));
    s_has_dirty   = false;
    s_boot_washed = false;
    return true;
}

void hal_display_set_orientation(epd_orientation_t orient) {
    s_orient    = orient;
    s_has_dirty = false;
}

epd_orientation_t hal_display_get_orientation(void) {
    return s_orient;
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
    s_has_dirty = false;
    return s_fb;
}

void hal_display_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (w == 0 || h == 0) return;
    uint16_t lw = hal_display_width();
    uint16_t lh = hal_display_height();
    if (x >= lw || y >= lh) return;
    uint16_t x1 = (uint32_t)x + w > lw ? lw : (uint16_t)(x + w);
    uint16_t y1 = (uint32_t)y + h > lh ? lh : (uint16_t)(y + h);
    if (!s_has_dirty) {
        s_dx0 = x; s_dy0 = y; s_dx1 = x1; s_dy1 = y1;
        s_has_dirty = true;
    } else {
        if (x < s_dx0)  s_dx0 = x;
        if (y < s_dy0)  s_dy0 = y;
        if (x1 > s_dx1) s_dx1 = x1;
        if (y1 > s_dy1) s_dy1 = y1;
    }
}

void hal_display_commit_frame(epd_refresh_mode_t mode) {
    if (!s_has_dirty) return;
    static const char *const k_names[] = { "DU", "GC16", "PART_GC16" };
    uint16_t lw = hal_display_width();
    uint16_t lh = hal_display_height();
    uint16_t x0 = (mode == EPD_REFRESH_FULL_GC16) ? 0  : s_dx0;
    uint16_t y0 = (mode == EPD_REFRESH_FULL_GC16) ? 0  : s_dy0;
    uint16_t x1 = (mode == EPD_REFRESH_FULL_GC16) ? lw : s_dx1;
    uint16_t y1 = (mode == EPD_REFRESH_FULL_GC16) ? lh : s_dy1;
    s_has_dirty = false;
    s_commit_count++;

    const char *mname = ((unsigned)mode < 3U) ? k_names[mode] : "GC16";
    printf("[EPD #%03u] mode=%-9s orient=%d rect=(%u,%u %ux%u) [HV->OFF]\n",
           (unsigned)s_commit_count, mname, (int)s_orient,
           (unsigned)x0, (unsigned)y0, (unsigned)(x1 - x0), (unsigned)(y1 - y0));

    if (s_dump_dir[0]) {
        char path[320];
        snprintf(path, sizeof(path), "%s/frame_%03u_%s.pgm",
                 s_dump_dir, (unsigned)s_commit_count, mname);
        (void)save_frame_pgm(path);
    }

#ifdef PP_USE_SDL2
    if (!s_headless) sdl_present_eink(mode);
#endif
}

void hal_display_commit_wake_hint(void) {
    if (!s_has_dirty) return;
    s_has_dirty = false;
#ifdef PP_USE_SDL2
    if (!s_headless) sdl_present_eink(EPD_REFRESH_FAST_DU);
#endif
}

void hal_display_commit_boot_anim_frame(bool finish_poweroff) {
    (void)finish_poweroff;
    if (!s_has_dirty) return;
    bool cold_wash = (s_commit_count == 0U && !s_boot_washed);
    if (cold_wash) s_boot_washed = true;
    s_has_dirty = false;
#ifdef PP_USE_SDL2
    if (!s_headless) {
        sdl_present_eink(cold_wash ? EPD_REFRESH_PARTIAL_GC16 : EPD_REFRESH_FAST_DU);
        SDL_Delay(55);
    }
#endif
}

void hal_display_set_dark_mode(bool enabled) {
    s_dark_mode = enabled;
}

void hal_display_set_gray8_mode(bool enabled) {
    s_gray8_mode = enabled;
    (void)s_gray8_mode;
}

/* ---- 2. 内存与时钟接口 / PSRAM & Clock ---- */

void *hal_psram_alloc(size_t bytes) {
    if (bytes == 0) bytes = 1;
    return calloc(1, bytes);
}

void hal_psram_free(void *ptr) {
    if (ptr) free(ptr);
}

uint64_t hal_uptime_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t real_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    return real_ms + s_sim_clock_offset_ms;
}

void hal_boot_set_opening_flag(bool opening) {
    (void)opening;
}

void hal_yield(void) {
}

/* ---- 3. 输入事件队列 / Input Event Wait ---- */

bool hal_input_wait_event(hal_input_event_t *out_ev, uint32_t timeout_ms) {
    memset(out_ev, 0, sizeof(*out_ev));
    out_ev->type = INPUT_EVT_NONE;

    if (s_headless) {
        while (s_step_idx < s_step_cnt) {
            script_step_t *st = &s_steps[s_step_idx++];
            switch (st->op) {
            case STEP_TAP:
                out_ev->type = INPUT_EVT_TOUCH_TAP;
                out_ev->x    = (uint16_t)st->a;
                out_ev->y    = (uint16_t)st->b;
                return true;
            case STEP_HOLD:
                out_ev->type = INPUT_EVT_TOUCH_LONG;
                out_ev->x    = (uint16_t)st->a;
                out_ev->y    = (uint16_t)st->b;
                return true;
            case STEP_SWIPE_L:
                out_ev->type = INPUT_EVT_TOUCH_SWIPE_L;
                out_ev->x    = (uint16_t)st->a;
                out_ev->y    = (uint16_t)st->b;
                return true;
            case STEP_SWIPE_R:
                out_ev->type = INPUT_EVT_TOUCH_SWIPE_R;
                out_ev->x    = (uint16_t)st->a;
                out_ev->y    = (uint16_t)st->b;
                return true;
            case STEP_KEY:
                out_ev->type   = st->evt_type;
                out_ev->key_id = st->key_id;
                return true;
            case STEP_WAIT_MS:
                if (st->a > 0) s_sim_clock_offset_ms += (uint64_t)st->a;
                return false;
            case STEP_BATTERY:
                s_battery_pct = st->a;
                s_sim_clock_offset_ms += 100;
                return false;
            case STEP_DUMP:
                if (save_frame_pgm(st->arg)) {
                    printf("[SIM] Saved frame -> %s\n", st->arg);
                }
                break;
            case STEP_QUIT:
                printf("[SIM] Script finished cleanly (%u commits, view=%d).\n",
                       (unsigned)s_commit_count, (int)pp_app_current_view());
                pp_app_shutdown();
                exit(0);
            default:
                break;
            }
        }
        printf("[SIM] End of script (%u commits, view=%d).\n",
               (unsigned)s_commit_count, (int)pp_app_current_view());
        pp_app_shutdown();
        exit(0);
    }

#ifdef PP_USE_SDL2
    uint64_t deadline = hal_uptime_ms() + timeout_ms;
    while (hal_uptime_ms() < deadline) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                pp_app_shutdown();
                exit(0);
            }
            if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                if (e.key.keysym.sym == SDLK_ESCAPE || e.key.keysym.sym == SDLK_q) {
                    pp_app_shutdown();
                    exit(0);
                }
                hal_key_id_t kid = HAL_KEY_NONE;
                if (e.key.keysym.sym == SDLK_LEFT || e.key.keysym.sym == SDLK_1) kid = HAL_KEY_1;
                else if (e.key.keysym.sym == SDLK_SPACE || e.key.keysym.sym == SDLK_2) kid = HAL_KEY_2;
                else if (e.key.keysym.sym == SDLK_RIGHT || e.key.keysym.sym == SDLK_3) kid = HAL_KEY_3;
                else if (e.key.keysym.sym == SDLK_p) kid = HAL_KEY_POWER;
                if (kid != HAL_KEY_NONE) {
                    s_kdown[kid] = true;
                    s_kdown_ms[kid] = hal_uptime_ms();
                    s_khold_fired[kid] = false;
                }
            } else if (e.type == SDL_KEYUP) {
                hal_key_id_t kid = HAL_KEY_NONE;
                if (e.key.keysym.sym == SDLK_LEFT || e.key.keysym.sym == SDLK_1) kid = HAL_KEY_1;
                else if (e.key.keysym.sym == SDLK_SPACE || e.key.keysym.sym == SDLK_2) kid = HAL_KEY_2;
                else if (e.key.keysym.sym == SDLK_RIGHT || e.key.keysym.sym == SDLK_3) kid = HAL_KEY_3;
                else if (e.key.keysym.sym == SDLK_p) kid = HAL_KEY_POWER;
                if (kid != HAL_KEY_NONE && s_kdown[kid]) {
                    s_kdown[kid] = false;
                    if (!s_khold_fired[kid]) {
                        out_ev->type   = INPUT_EVT_KEY_SHORT;
                        out_ev->key_id = (uint8_t)kid;
                        return true;
                    }
                }
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                int ww = 1, wh = 1;
                uint16_t lw = hal_display_width(), lh = hal_display_height();
                SDL_GetWindowSize(s_win, &ww, &wh);
                int mx = (e.button.x * (int)lw) / (ww > 0 ? ww : 1);
                int my = (e.button.y * (int)lh) / (wh > 0 ? wh : 1);
                if (mx < 0) mx = 0; else if (mx >= (int)lw) mx = (int)lw - 1;
                if (my < 0) my = 0; else if (my >= (int)lh) my = (int)lh - 1;
                s_mouse_down  = true;
                s_mdown_x     = mx;
                s_mdown_y     = my;
                s_mdown_ms    = hal_uptime_ms();
                s_mhold_fired = false;
            } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT && s_mouse_down) {
                int ww = 1, wh = 1;
                uint16_t lw = hal_display_width(), lh = hal_display_height();
                SDL_GetWindowSize(s_win, &ww, &wh);
                int rx = (e.button.x * (int)lw) / (ww > 0 ? ww : 1);
                int ry = (e.button.y * (int)lh) / (wh > 0 ? wh : 1);
                if (rx < 0) rx = 0; else if (rx >= (int)lw) rx = (int)lw - 1;
                if (ry < 0) ry = 0; else if (ry >= (int)lh) ry = (int)lh - 1;
                s_mouse_down = false;
                if (!s_mhold_fired) {
                    int dx = rx - s_mdown_x;
                    int dy = ry - s_mdown_y;
                    if (abs(dx) >= 64 && abs(dx) > abs(dy)) {
                        out_ev->type = (dx < 0) ? INPUT_EVT_TOUCH_SWIPE_L : INPUT_EVT_TOUCH_SWIPE_R;
                        out_ev->x    = (uint16_t)s_mdown_x;
                        out_ev->y    = (uint16_t)s_mdown_y;
                        return true;
                    } else if (abs(dx) <= 28 && abs(dy) <= 28) {
                        out_ev->type = INPUT_EVT_TOUCH_TAP;
                        out_ev->x    = (uint16_t)rx;
                        out_ev->y    = (uint16_t)ry;
                        return true;
                    }
                }
            }
        }

        uint64_t now = hal_uptime_ms();
        for (int k = 1; k <= 4; ++k) {
            if (s_kdown[k] && !s_khold_fired[k] && (now - s_kdown_ms[k]) >= 500U) {
                s_khold_fired[k] = true;
                out_ev->type   = INPUT_EVT_KEY_LONG;
                out_ev->key_id = (uint8_t)k;
                return true;
            }
        }
        if (s_mouse_down && !s_mhold_fired && (now - s_mdown_ms) >= 420U) {
            s_mhold_fired = true;
            out_ev->type = INPUT_EVT_TOUCH_LONG;
            out_ev->x    = (uint16_t)s_mdown_x;
            out_ev->y    = (uint16_t)s_mdown_y;
            return true;
        }
        SDL_Delay(10);
    }
#else
    (void)timeout_ms;
#endif
    return false;
}

/* ---- 4. 存储、USB MSC、无线扫码管理台与离线 OTA / Storage, Transfer & OTA ---- */

const char *hal_assets_root(void) { return s_assets_dir; }
const char *hal_state_root(void)  { return s_state_dir; }
const char *hal_sdcard_root(void) { return s_sdcard_dir; }

bool hal_storage_mount(const char *mount_point) {
    if (s_no_sd_forced) {
        s_sd_mounted = false;
        return false;
    }
    if (mount_point && mount_point[0] && mount_point != s_sdcard_dir) {
        snprintf(s_sdcard_dir, sizeof(s_sdcard_dir), "%s", mount_point);
    }
    ensure_dir_p(s_sdcard_dir);
    s_sd_mounted = true;
    return true;
}

void hal_storage_unmount(void) {
    s_sd_mounted = false;
}

bool hal_storage_is_mounted(void) {
    return s_sd_mounted && !s_usb_msc_on;
}

uint32_t hal_storage_free_mb(void) {
    return hal_storage_is_mounted() ? 14336U : 0U;
}

bool hal_usb_msc_start(void) {
    s_usb_msc_on = true;
    return true;
}

void hal_usb_msc_stop(void) {
    s_usb_msc_on = false;
}

bool hal_wifi_portal_start(char *out_ssid, size_t ssid_cap,
                           char *out_pwd, size_t pwd_cap,
                           char *out_url, size_t url_cap,
                           bool *out_is_sta) {
    s_portal_on = true;
    s_portal_last_ms = hal_uptime_ms();
    if (out_ssid && ssid_cap) snprintf(out_ssid, ssid_cap, "PicoPure-SIM");
    if (out_pwd && pwd_cap)   out_pwd[0] = '\0';
    if (out_url && url_cap)   snprintf(out_url, url_cap, "http://192.168.4.1");
    if (out_is_sta)           *out_is_sta = false;
    return true;
}

bool hal_wifi_portal_poll(uint32_t *out_idle_remain_sec,
                          char *out_status, size_t status_cap) {
    if (!s_portal_on) return false;
    uint64_t elapsed = (hal_uptime_ms() - s_portal_last_ms) / 1000ULL;
    if (elapsed >= 300ULL) {
        s_portal_on = false;
        if (out_idle_remain_sec) *out_idle_remain_sec = 0;
        return false;
    }
    if (out_idle_remain_sec) *out_idle_remain_sec = (uint32_t)(300ULL - elapsed);
    if (out_status && status_cap) snprintf(out_status, status_cap, "模拟器无线就绪 · 等待扫码上传");
    return true;
}

static bool     s_portal_pin_req    = false;
static char     s_portal_pin[8]     = "482915";
static int16_t  s_sim_tz_min        = 480;
static bool     s_sim_charge_led    = true;
static bool     s_sim_auto_rot      = false;
static uint64_t s_sim_unix_base_sec = 0;
static uint64_t s_sim_unix_base_ms  = 0;

void hal_wifi_portal_stop(void) {
    s_portal_on = false;
}

void hal_wifi_portal_set_pin_required(bool required) {
    s_portal_pin_req = required;
}

bool hal_wifi_portal_get_pin(char *out_pin, size_t cap) {
    if (!out_pin || cap == 0) return false;
    snprintf(out_pin, cap, "%s", s_portal_pin);
    return true;
}

bool hal_ota_apply_local_file(const char *bin_path, char *err_buf, size_t err_cap) {
    FILE *fp = fopen(bin_path, "rb");
    if (!fp) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "未找到 update.bin");
        return false;
    }
    fclose(fp);
    if (err_buf && err_cap) snprintf(err_buf, err_cap, "模拟器已校验 update.bin（真机将重启切槽）");
    return false;
}

/* ---- 5. PMU、深睡与断电 / PMU, Deep Sleep & Cutoff ---- */

bool hal_pmu_get_status(hal_pmu_status_t *out_status) {
    if (!out_status) return false;
    memset(out_status, 0, sizeof(*out_status));
    out_status->battery_percent = (uint8_t)s_battery_pct;
    out_status->battery_mv      = (uint16_t)(3300 + s_battery_pct * 8);
    out_status->is_charging     = false;
    out_status->vcom_mv         = s_vcom_mv;
    out_status->ambient_temp_c  = 24;
    if (s_sim_unix_base_sec > 0) {
        uint64_t now_ms = hal_uptime_ms();
        uint64_t elapsed_sec = (now_ms >= s_sim_unix_base_ms) ? ((now_ms - s_sim_unix_base_ms) / 1000ULL) : 0ULL;
        int64_t local_sec = (int64_t)(s_sim_unix_base_sec + elapsed_sec) + (int64_t)s_sim_tz_min * 60LL;
        time_t tt = (time_t)local_sec;
        struct tm tm_v;
        if (gmtime_r(&tt, &tm_v)) {
            out_status->year   = (uint16_t)(tm_v.tm_year + 1900);
            out_status->month  = (uint8_t)(tm_v.tm_mon + 1);
            out_status->day    = (uint8_t)tm_v.tm_mday;
            out_status->hour   = (uint8_t)tm_v.tm_hour;
            out_status->minute = (uint8_t)tm_v.tm_min;
            return true;
        }
    }
    out_status->year            = 2026;
    out_status->month           = 11;
    out_status->day             = 29;
    out_status->hour            = 9;
    out_status->minute          = 30;
    return true;
}

void hal_pmu_enter_sleep_ex(hal_sleep_mode_t mode, uint32_t hybrid_timeout_sec) {
    static const char *const k_m[3] = { "HYBRID", "LIGHT", "DEEP" };
    printf("[SIM] Entering pocket-safe %s Sleep (timeout=%us, CST836U=HIBERNATE, Wake=PowerKey).\n",
           k_m[(unsigned)mode % 3U], (unsigned)hybrid_timeout_sec);
    if (s_headless) {
        pp_app_shutdown();
        exit(0);
    }
}

void hal_pmu_enter_deep_sleep(void) {
    hal_pmu_enter_sleep_ex(HAL_SLEEP_MODE_DEEP, 0U);
}

void hal_pmu_power_off(void) {
    printf("[SIM] CW32L010 main rail power-off triggered (safe cutoff).\n");
    if (s_headless) {
        pp_app_shutdown();
        exit(0);
    }
}

void hal_pmu_set_wake_led(bool active) {
    (void)active;
}

bool hal_pmu_set_time(uint64_t unix_sec, int16_t tz_offset_min) {
    if (unix_sec < 1577836800ULL || unix_sec > 4102444800ULL) return false;
    s_sim_unix_base_sec = unix_sec;
    s_sim_unix_base_ms  = hal_uptime_ms();
    hal_pmu_set_timezone(tz_offset_min);
    return true;
}

void hal_pmu_set_timezone(int16_t tz_offset_min) {
    if (tz_offset_min < -720) tz_offset_min = -720;
    if (tz_offset_min > 840)  tz_offset_min = 840;
    s_sim_tz_min = tz_offset_min;
}

int16_t hal_pmu_get_timezone(void) {
    return s_sim_tz_min;
}

bool hal_pmu_set_charge_led(bool enabled) {
    s_sim_charge_led = enabled;
    return true;
}

void hal_sensor_set_auto_rotate(bool enabled) {
    s_sim_auto_rot = enabled;
}

bool hal_sensor_poll_orientation(epd_orientation_t *out_orient) {
    (void)out_orient;
    (void)s_sim_auto_rot;
    (void)s_sim_tz_min;
    (void)s_sim_charge_led;
    (void)s_portal_pin_req;
    return false;
}

/* ---- 命令行脚本解析与主函数 / CLI Parser & Entry ---- */

static void parse_script(const char *spec) {
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s", spec);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ";", &save);
         tok && s_step_cnt < MAX_SCRIPT_STEPS;
         tok = strtok_r(NULL, ";", &save)) {
        script_step_t *st = &s_steps[s_step_cnt];
        memset(st, 0, sizeof(*st));
        if (sscanf(tok, "tap:%d,%d", &st->a, &st->b) == 2) {
            st->op = STEP_TAP;
            s_step_cnt++;
        } else if (sscanf(tok, "hold:%d,%d", &st->a, &st->b) == 2) {
            st->op = STEP_HOLD;
            s_step_cnt++;
        } else if (sscanf(tok, "swipel:%d,%d", &st->a, &st->b) == 2) {
            st->op = STEP_SWIPE_L;
            s_step_cnt++;
        } else if (sscanf(tok, "swiper:%d,%d", &st->a, &st->b) == 2) {
            st->op = STEP_SWIPE_R;
            s_step_cnt++;
        } else if (strncmp(tok, "key", 3) == 0) {
            int k = tok[3] - '0';
            st->op       = STEP_KEY;
            st->key_id   = (uint8_t)((k >= 1 && k <= 3) ? k : HAL_KEY_POWER);
            st->evt_type = strstr(tok, "long") ? INPUT_EVT_KEY_LONG : INPUT_EVT_KEY_SHORT;
            s_step_cnt++;
        } else if (sscanf(tok, "wait:%d", &st->a) == 1) {
            st->op = STEP_WAIT_MS;
            s_step_cnt++;
        } else if (sscanf(tok, "batt:%d", &st->a) == 1) {
            st->op = STEP_BATTERY;
            s_step_cnt++;
        } else if (strncmp(tok, "dump:", 5) == 0) {
            st->op = STEP_DUMP;
            snprintf(st->arg, sizeof(st->arg), "%s", tok + 5);
            s_step_cnt++;
        } else if (strcmp(tok, "quit") == 0) {
            st->op = STEP_QUIT;
            s_step_cnt++;
        }
    }
}

int main(int argc, char **argv) {
#ifdef PP_USE_SDL2
    s_headless = false;
#else
    s_headless = true;
#endif

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--assets") == 0 && i + 1 < argc) {
            snprintf(s_assets_dir, sizeof(s_assets_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) {
            snprintf(s_state_dir, sizeof(s_state_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--sdcard") == 0 && i + 1 < argc) {
            snprintf(s_sdcard_dir, sizeof(s_sdcard_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--dump-dir") == 0 && i + 1 < argc) {
            snprintf(s_dump_dir, sizeof(s_dump_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--no-sd") == 0) {
            s_sd_mounted   = false;
            s_no_sd_forced = true;
        } else if (strcmp(argv[i], "--safe-mode") == 0) {
            s_safe_mode = true;
        } else if (strcmp(argv[i], "--headless") == 0) {
            s_headless = true;
        } else if (strcmp(argv[i], "--smoke") == 0) {
            s_headless = true;
            parse_script("key3:short;key3:short;key2:long;quit");
        } else if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) {
            s_headless = true;
            parse_script(argv[++i]);
        }
    }

    ensure_dir_p(s_state_dir);
    if (s_sd_mounted) {
        char sub[320];
        ensure_dir_p(s_sdcard_dir);
        snprintf(sub, sizeof(sub), "%s/Books", s_sdcard_dir); ensure_dir_p(sub);
        snprintf(sub, sizeof(sub), "%s/Fonts", s_sdcard_dir); ensure_dir_p(sub);
        snprintf(sub, sizeof(sub), "%s/Dicts", s_sdcard_dir); ensure_dir_p(sub);
    }
    if (s_dump_dir[0]) ensure_dir_p(s_dump_dir);

#ifdef PP_USE_SDL2
    if (!s_headless) {
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            fprintf(stderr, "SDL_Init failed (%s), falling back to headless.\n", SDL_GetError());
            s_headless = true;
        } else {
            s_win = SDL_CreateWindow("墨简 PicoPure Simulator (Left/1=KEY1 Space/2=KEY2 Right/3=KEY3 P=Power)",
                                     SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     (int)(EPD_PORTRAIT_WIDTH * s_win_scale),
                                     (int)(EPD_PORTRAIT_HEIGHT * s_win_scale),
                                     SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
            s_ren = SDL_CreateRenderer(s_win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        }
    }
#endif

    hal_display_init(-1620);
    pp_startup_opts_t opts = {
        .safe_mode_recovery = s_safe_mode,
        .factory_vcom_mv    = -1620,
    };
    if (!pp_app_init(&opts)) {
        fprintf(stderr, "pp_app_init failed (check --assets path: %s)\n", s_assets_dir);
        return 1;
    }

    pp_app_run_loop();
    return 0;
}
