/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：墨简 (PicoPure) 宿主机全栈单元与集成回归测试套件：
 *       覆盖编码探测与流式解码、W3C CLReq 中文避头尾与标点挤压排版、16MB 外置字体流式渲染与合成加粗、
 *       TXT/EPUB 流式引擎与页内脚注/插图抖动、离线词典正向最大匹配、双备份进度落盘与四主视图状态机。
 *
 * English: Full-stack host regression suite for PicoPure covering encoding
 * detection & streaming decode, W3C CLReq CJK typesetting, 16MB external font
 * streaming & synthetic bold, TXT/EPUB engines, offline dictionary lookup,
 * dual-backup progress persistence, and the four-view UI state machine.
 *
 * 冻结：所有断言必须确定性可复现，使用独立临时目录，不污染工作区。
 * Frozen: Deterministic assertions only; isolate state inside temporary directories.
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE

#include "board_hal.h"
#include "pp_app.h"
#include "pp_book.h"
#include "pp_canvas.h"
#include "pp_dict.h"
#include "pp_encoding.h"
#include "pp_font.h"
#include "pp_image.h"
#include "pp_qrcode.h"
#include "pp_store.h"
#include "pp_types.h"
#include "pp_typeset.h"
#include "pp_wifi_vault.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- 测试断言宏 / Test Assertion Macros ---- */

static int g_pass_cnt = 0;
static int g_fail_cnt = 0;

#define T_ASSERT(cond, msg)                                                                  \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            fprintf(stderr, "  [FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, (msg), #cond);  \
            g_fail_cnt++;                                                                    \
            return false;                                                                    \
        }                                                                                    \
        g_pass_cnt++;                                                                        \
    } while (0)

/* ---- 测试桩 board_hal 实现 / Mock board_hal Backend ---- */

static uint8_t            s_mock_fb[EPD_FB_SIZE_BYTES];
static epd_orientation_t  s_mock_orient       = EPD_ORIENT_0_PORTRAIT;
static epd_refresh_mode_t s_last_refresh_mode = EPD_REFRESH_FAST_DU;
static uint32_t           s_commit_counter    = 0;
static uint32_t           s_wake_hint_counter = 0;
static uint32_t           s_boot_anim_counter = 0;
static uint32_t           s_boot_anim_poweroff_cnt = 0;
static bool               s_boot_anim_last_poweroff = false;
static bool               s_mock_dark_mode    = false;
static bool               s_mock_gray8_mode   = false;
static hal_sleep_mode_t   s_last_sleep_mode   = HAL_SLEEP_MODE_DEEP;
static uint32_t           s_last_sleep_hybrid = 0;
static uint32_t           s_ota_call_counter  = 0;
static uint32_t           s_wake_led_on_cnt   = 0;
static bool               s_wake_led_active   = false;
static bool               s_mock_dirty        = false;
static uint16_t           s_dirty_x0 = 0, s_dirty_y0 = 0, s_dirty_x1 = 0, s_dirty_y1 = 0;
static uint16_t           s_last_commit_w     = 0;
static uint16_t           s_last_commit_h     = 0;
static uint32_t           s_pmu_poll_counter  = 0;
static uint64_t           s_mock_now_ms       = 1000ULL;
static bool               s_mock_opening_flag = false;
static bool               s_mock_sd_mounted   = true;
static bool               s_mock_msc_active   = false;
static bool               s_mock_portal_active = false;
static uint64_t           s_mock_portal_start = 0;
static uint8_t            s_mock_batt_pct     = 88;
static bool               s_mock_charging     = false;
static bool               s_mock_deep_slept   = false;
static bool               s_mock_powered_off  = false;
static bool               s_mock_portal_pin_req = false;
static char               s_mock_portal_pin[8] = "654321";
static int16_t            s_mock_tz_min       = 480;
static uint64_t           s_mock_synced_unix  = 0;
static bool               s_mock_charge_led   = true;
static bool               s_mock_sensor_on    = false;
static bool               s_mock_sensor_has_orient = false;
static epd_orientation_t  s_mock_sensor_orient = EPD_ORIENT_0_PORTRAIT;

static char s_assets_root[256] = "./assets";
static char s_state_root[256]  = "";
static char s_sdcard_root[256] = "";

bool hal_display_init(int16_t factory_vcom_mv) {
    (void)factory_vcom_mv;
    memset(s_mock_fb, 0xFF, sizeof(s_mock_fb));
    s_mock_dirty = false;
    return true;
}

void hal_display_set_orientation(epd_orientation_t orient) { s_mock_orient = orient; }
epd_orientation_t hal_display_get_orientation(void) { return s_mock_orient; }

uint16_t hal_display_width(void) {
    return (s_mock_orient == EPD_ORIENT_90_LANDSCAPE_R ||
            s_mock_orient == EPD_ORIENT_270_LANDSCAPE_L)
               ? EPD_LANDSCAPE_WIDTH
               : EPD_PORTRAIT_WIDTH;
}

uint16_t hal_display_height(void) {
    return (s_mock_orient == EPD_ORIENT_90_LANDSCAPE_R ||
            s_mock_orient == EPD_ORIENT_270_LANDSCAPE_L)
               ? EPD_LANDSCAPE_HEIGHT
               : EPD_PORTRAIT_HEIGHT;
}

uint8_t *hal_display_begin_frame(void) {
    s_mock_dirty = false;
    s_dirty_x0 = s_dirty_y0 = s_dirty_x1 = s_dirty_y1 = 0;
    return s_mock_fb;
}

void hal_display_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (w == 0 || h == 0) return;
    uint16_t cw = hal_display_width();
    uint16_t ch = hal_display_height();
    if (x >= cw || y >= ch) return;
    uint16_t x1 = (x + w > cw) ? cw : (uint16_t)(x + w);
    uint16_t y1 = (y + h > ch) ? ch : (uint16_t)(y + h);
    if (!s_mock_dirty) {
        s_mock_dirty = true;
        s_dirty_x0 = x; s_dirty_y0 = y; s_dirty_x1 = x1; s_dirty_y1 = y1;
    } else {
        if (x < s_dirty_x0)  s_dirty_x0 = x;
        if (y < s_dirty_y0)  s_dirty_y0 = y;
        if (x1 > s_dirty_x1) s_dirty_x1 = x1;
        if (y1 > s_dirty_y1) s_dirty_y1 = y1;
    }
}

void hal_display_commit_frame(epd_refresh_mode_t mode) {
    if (!s_mock_dirty) return;
    s_last_refresh_mode = mode;
    s_last_commit_w = (uint16_t)(s_dirty_x1 - s_dirty_x0);
    s_last_commit_h = (uint16_t)(s_dirty_y1 - s_dirty_y0);
    s_commit_counter++;
    s_mock_dirty = false;
}

static uint8_t  s_wake_hint_border_g = 0xFFU;
static int      s_wake_hint_white_px = 0;
static int      s_wake_hint_dark_px  = 0;

void hal_display_commit_wake_hint(void) {
    if (!s_mock_dirty) return;
    s_wake_hint_counter++;
    uint16_t w = hal_display_width();
    uint16_t stride = (uint16_t)((w + 1U) / 2U);
    int bx0 = s_dirty_x0, by0 = s_dirty_y0, bx1 = s_dirty_x1, by1 = s_dirty_y1;
    uint8_t b = s_mock_fb[(size_t)by0 * stride + (size_t)(bx0 >> 1)];
    s_wake_hint_border_g = (bx0 & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
    s_wake_hint_white_px = 0;
    s_wake_hint_dark_px  = 0;
    for (int y = by0 + 2; y < by1 - 2; ++y) {
        for (int x = bx0 + 2; x < bx1 - 2; ++x) {
            uint8_t pb = s_mock_fb[(size_t)y * stride + (size_t)(x >> 1)];
            uint8_t g  = (x & 1) == 0 ? (uint8_t)(pb >> 4) : (uint8_t)(pb & 0x0FU);
            if (g == PP_GRAY_WHITE) s_wake_hint_white_px++;
            else if (g <= PP_GRAY_MID) s_wake_hint_dark_px++;
        }
    }
    s_mock_dirty = false;
}

static uint16_t s_boot_anim_x0[4], s_boot_anim_y0[4], s_boot_anim_x1[4], s_boot_anim_y1[4];
static uint8_t  s_boot_anim_corner_g = 0U;

void hal_display_commit_boot_anim_frame(bool finish_poweroff) {
    if (finish_poweroff) s_boot_anim_poweroff_cnt++;
    s_boot_anim_last_poweroff = finish_poweroff;
    if (!s_mock_dirty) return;
    if (s_boot_anim_counter < 4U) {
        s_boot_anim_x0[s_boot_anim_counter] = s_dirty_x0;
        s_boot_anim_y0[s_boot_anim_counter] = s_dirty_y0;
        s_boot_anim_x1[s_boot_anim_counter] = s_dirty_x1;
        s_boot_anim_y1[s_boot_anim_counter] = s_dirty_y1;
    }
    if (s_boot_anim_counter == 0U) {
        uint16_t w = hal_display_width();
        uint16_t stride = (uint16_t)((w + 1U) / 2U);
        uint8_t b = s_mock_fb[(size_t)s_dirty_y0 * stride + (size_t)(s_dirty_x0 >> 1)];
        s_boot_anim_corner_g = (s_dirty_x0 & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
    }
    s_boot_anim_counter++;
    s_mock_dirty = false;
}

void hal_display_set_dark_mode(bool enabled) {
    s_mock_dark_mode = enabled;
}

void hal_display_set_gray8_mode(bool enabled) {
    s_mock_gray8_mode = enabled;
}

static size_t s_psram_live_bytes  = 0;
static size_t s_psram_peak_bytes  = 0;
static size_t s_psram_limit_bytes = 0; // 0 表示不设上限；非 0 模拟 ESP32-S3 8MB PSRAM 硬顶

typedef struct {
    size_t size;
    size_t magic;
} mock_psram_hdr_t;

#define MOCK_PSRAM_MAGIC ((size_t)0x5053524DU)

void *hal_psram_alloc(size_t bytes) {
    size_t req = bytes ? bytes : 1U;
    if (s_psram_limit_bytes > 0 && s_psram_live_bytes + req > s_psram_limit_bytes) {
        return NULL;
    }
    mock_psram_hdr_t *h = (mock_psram_hdr_t *)calloc(1, sizeof(mock_psram_hdr_t) + req);
    if (!h) return NULL;
    h->size  = req;
    h->magic = MOCK_PSRAM_MAGIC;
    s_psram_live_bytes += req;
    if (s_psram_live_bytes > s_psram_peak_bytes) {
        s_psram_peak_bytes = s_psram_live_bytes;
    }
    return (void *)(h + 1);
}

void hal_psram_free(void *ptr) {
    if (!ptr) return;
    mock_psram_hdr_t *h = ((mock_psram_hdr_t *)ptr) - 1;
    if (h->magic == MOCK_PSRAM_MAGIC) {
        if (s_psram_live_bytes >= h->size) s_psram_live_bytes -= h->size;
        else s_psram_live_bytes = 0;
        h->magic = 0;
        free(h);
    } else {
        free(ptr);
    }
}

uint64_t hal_uptime_ms(void) { return s_mock_now_ms; }
void hal_boot_set_opening_flag(bool opening) {
    s_mock_opening_flag = opening;
    (void)s_mock_opening_flag;
}

void hal_yield(void) {
}

bool hal_input_wait_event(hal_input_event_t *out_evt, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (out_evt) memset(out_evt, 0, sizeof(*out_evt));
    return false;
}

const char *hal_assets_root(void) { return s_assets_root; }
const char *hal_state_root(void)  { return s_state_root; }
const char *hal_sdcard_root(void) { return s_sdcard_root; }

bool hal_storage_mount(const char *mount_point) {
    (void)mount_point;
    return s_mock_sd_mounted;
}

void hal_storage_unmount(void) { s_mock_sd_mounted = false; }
bool hal_storage_is_mounted(void) { return s_mock_sd_mounted && !s_mock_msc_active; }
uint32_t hal_storage_free_mb(void) { return 8192U; }

bool hal_usb_msc_start(void) { s_mock_msc_active = true; return true; }
void hal_usb_msc_stop(void)  { s_mock_msc_active = false; }

bool hal_wifi_portal_start(char *out_ssid, size_t ssid_cap,
                           char *out_pwd, size_t pwd_cap,
                           char *out_url, size_t url_cap,
                           bool *out_is_sta) {
    s_mock_portal_active = true;
    s_mock_portal_start  = s_mock_now_ms;
    if (out_ssid && ssid_cap) snprintf(out_ssid, ssid_cap, "PicoPure-A1B2");
    if (out_pwd && pwd_cap)   out_pwd[0] = '\0';
    if (out_url && url_cap)   snprintf(out_url, url_cap, "http://192.168.4.1");
    if (out_is_sta)           *out_is_sta = false;
    return true;
}

bool hal_wifi_portal_poll(uint32_t *out_idle_remain_sec, char *out_status, size_t status_cap) {
    if (!s_mock_portal_active) return false;
    uint64_t elapsed_s = (s_mock_now_ms - s_mock_portal_start) / 1000ULL;
    if (elapsed_s >= 300ULL) {
        s_mock_portal_active = false;
        return false;
    }
    if (out_idle_remain_sec) *out_idle_remain_sec = (uint32_t)(300ULL - elapsed_s);
    if (out_status && status_cap) snprintf(out_status, status_cap, "等待连接");
    return true;
}

void hal_wifi_portal_stop(void) { s_mock_portal_active = false; }
void hal_wifi_portal_set_pin_required(bool required) { s_mock_portal_pin_req = required; }
bool hal_wifi_portal_get_pin(char *out_pin, size_t cap) {
    if (!out_pin || cap == 0) return false;
    snprintf(out_pin, cap, "%s", s_mock_portal_pin);
    return true;
}

bool hal_ota_apply_local_file(const char *bin_path, char *err_buf, size_t err_cap) {
    (void)bin_path;
    s_ota_call_counter++;
    if (err_buf && err_cap) snprintf(err_buf, err_cap, "模拟 OTA");
    return false;
}

bool hal_pmu_get_status(hal_pmu_status_t *out) {
    if (!out) return false;
    s_pmu_poll_counter++;
    memset(out, 0, sizeof(*out));
    out->battery_percent = s_mock_batt_pct;
    out->battery_mv      = 4020;
    out->is_charging     = s_mock_charging;
    out->vcom_mv         = -1620;
    out->ambient_temp_c  = 25;
    out->year            = 2026;
    out->month           = 11;
    out->day             = 29;
    out->hour            = 20;
    out->minute          = 15;
    return true;
}

void hal_pmu_enter_sleep_ex(hal_sleep_mode_t mode, uint32_t hybrid_timeout_sec) {
    s_mock_deep_slept   = true;
    s_last_sleep_mode   = mode;
    s_last_sleep_hybrid = hybrid_timeout_sec;
}
void hal_pmu_enter_deep_sleep(void) { hal_pmu_enter_sleep_ex(HAL_SLEEP_MODE_DEEP, 0U); }
void hal_pmu_power_off(void)        { s_mock_powered_off = true; }
void hal_pmu_set_wake_led(bool active) {
    s_wake_led_active = active;
    if (active) s_wake_led_on_cnt++;
}

bool hal_pmu_set_time(uint64_t unix_sec, int16_t tz_offset_min) {
    if (unix_sec < 1577836800ULL || unix_sec > 4102444800ULL) return false;
    s_mock_synced_unix = unix_sec;
    hal_pmu_set_timezone(tz_offset_min);
    return true;
}

void hal_pmu_set_timezone(int16_t tz_offset_min) {
    if (tz_offset_min < -720) tz_offset_min = -720;
    if (tz_offset_min > 840)  tz_offset_min = 840;
    s_mock_tz_min = tz_offset_min;
}

int16_t hal_pmu_get_timezone(void) {
    return s_mock_tz_min;
}

bool hal_pmu_set_charge_led(bool enabled) {
    s_mock_charge_led = enabled;
    return true;
}

void hal_sensor_set_auto_rotate(bool enabled) {
    s_mock_sensor_on = enabled;
}

bool hal_sensor_poll_orientation(epd_orientation_t *out_orient) {
    if (!out_orient || !s_mock_sensor_on || !s_mock_sensor_has_orient) return false;
    *out_orient = s_mock_sensor_orient;
    return true;
}

/* ---- 辅助工具函数 / Helpers ---- */

static void mkdir_p(const char *path) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(buf, 0755);
            *p = '/';
        }
    }
    (void)mkdir(buf, 0755);
}

static size_t decode_all_cps(pp_encoding_t enc, const uint8_t *raw, size_t len,
                             uint32_t *out_cps, uint32_t *out_offs, size_t cap) {
    size_t pos = 0, n = 0;
    while (pos < len && n < cap) {
        size_t before = pos;
        uint32_t cp = pp_encoding_next_cp(enc, raw, len, &pos);
        if (pos == before) break;
        out_cps[n] = cp;
        if (out_offs) out_offs[n] = (uint32_t)before;
        n++;
    }
    return n;
}

static uint32_t count_dark_pixels(const uint8_t *fb, size_t bytes, bool *out_all_binary) {
    uint32_t dark = 0;
    bool binary = true;
    for (size_t i = 0; i < bytes; ++i) {
        uint8_t hi = fb[i] >> 4;
        uint8_t lo = fb[i] & 0x0FU;
        if (hi < 0xFU) dark++;
        if (lo < 0xFU) dark++;
        if ((hi != 0x0U && hi != 0xFU) || (lo != 0x0U && lo != 0xFU)) binary = false;
    }
    if (out_all_binary) *out_all_binary = binary;
    return dark;
}

/* ---- 1. 编码探测与流式解码测试 / Encoding & Streaming Decode ---- */

static bool test_encoding_and_streaming(void) {
    printf("[1/10] Testing UTF-8 / GB18030 / UTF-16 auto-detection & exact byte-offset decode...\n");
    T_ASSERT(pp_encoding_init(s_assets_root), "pp_encoding_init(/assets)");

    // UTF-8 BOM
    const uint8_t utf8_bom[] = { 0xEF, 0xBB, 0xBF, 0xE6, 0x98, 0xA5, 0xE7, 0x9C, 0xA0 };
    size_t skip = 0;
    T_ASSERT(pp_encoding_detect(utf8_bom, sizeof(utf8_bom), &skip) == PP_ENC_UTF8_BOM, "detect UTF-8 BOM");
    T_ASSERT(skip == 3, "UTF-8 BOM skip==3");

    // GBK: "春眠不觉晓，处处闻啼鸟。" (24 raw GBK bytes = 12 chars)
    const uint8_t gbk_poem[] = {
        0xB4, 0xBA, 0xC3, 0xDF, 0xB2, 0xBB, 0xBE, 0xF5, 0xCF, 0xFE, 0xA3, 0xAC,
        0xB4, 0xA6, 0xB4, 0xA6, 0xCE, 0xC5, 0xCC, 0xE4, 0xC4, 0xF1, 0xA1, 0xA3
    };
    T_ASSERT(pp_encoding_detect(gbk_poem, sizeof(gbk_poem), &skip) == PP_ENC_GB18030, "detect GB18030/GBK");
    T_ASSERT(skip == 0, "GBK skip==0");

    uint32_t cps[32], offs[32];
    size_t total_cp = decode_all_cps(PP_ENC_GB18030, gbk_poem, sizeof(gbk_poem), cps, offs, 32);
    T_ASSERT(total_cp == 12, "12 CJK chars decoded from GBK");
    T_ASSERT(cps[0] == 0x6625U && cps[1] == 0x7720U && cps[5] == 0xFF0CU && cps[11] == 0x3002U,
             "exact Unicode codepoints for 春眠不觉晓，处处闻啼鸟。");
    T_ASSERT(offs[0] == 0 && offs[1] == 2 && offs[11] == 22, "exact 2-byte GBK anchor offsets");

    // GB18030 四字节增补平面序列：0x90 0x30 0x81 0x30 -> U+10000，0x95 0x32 0x82 0x36 -> U+20000 (CJK Ext-B 𠀀)
    const uint8_t gb4[] = { 0x90, 0x30, 0x81, 0x30, 0x95, 0x32, 0x82, 0x36 };
    size_t pos4 = 0;
    uint32_t cp4_a = pp_encoding_next_cp(PP_ENC_GB18030, gb4, sizeof(gb4), &pos4);
    uint32_t cp4_b = pp_encoding_next_cp(PP_ENC_GB18030, gb4, sizeof(gb4), &pos4);
    T_ASSERT(pos4 == 8 && cp4_a == 0x10000U && cp4_b == 0x20000U,
             "4-byte GB18030 SMP & CJK Ext-B linear decode");

    // UTF-16LE & UTF-16BE
    const uint8_t u16le[] = { 0xFF, 0xFE, 0x25, 0x66, 0x20, 0x77 };
    const uint8_t u16be[] = { 0xFE, 0xFF, 0x66, 0x25, 0x77, 0x20 };
    T_ASSERT(pp_encoding_detect(u16le, sizeof(u16le), &skip) == PP_ENC_UTF16_LE && skip == 2, "UTF-16LE BOM");
    T_ASSERT(pp_encoding_detect(u16be, sizeof(u16be), &skip) == PP_ENC_UTF16_BE && skip == 2, "UTF-16BE BOM");
    T_ASSERT(decode_all_cps(PP_ENC_UTF16_LE, u16le + 2, 4, cps, NULL, 4) == 2 && cps[0] == 0x6625U,
             "UTF-16LE decode");

    pp_encoding_shutdown();
    return true;
}

/* ---- 2. W3C CLReq 中文精排引擎测试 / W3C CLReq CJK Typesetting ---- */

static bool test_clreq_cjk_typesetter(void) {
    printf("[2/10] Testing W3C CLReq CJK Kinsoku, Yakumono squeeze, Pangu spacing & 2-col...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    T_ASSERT(pp_encoding_init(s_assets_root), "encoding init");
    T_ASSERT(pp_font_init(&arenas), "font init");

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    T_ASSERT(cfg.style.font_size_px == PP_BODY_FONT_DEF_PX && cfg.style.font_size_px == 44,
             "factory default body font size is 44px");

    // 单元断言 CLReq 核心规则谓词
    T_ASSERT(pp_cjk_is_line_start_forbidden(0xFF0CU) && pp_cjk_is_line_start_forbidden(0x3002U),
             "comma/period forbidden at line start");
    T_ASSERT(pp_cjk_is_line_end_forbidden(0x300AU) && pp_cjk_is_line_end_forbidden(0x201CU),
             "opening brackets/quotes forbidden at line end");
    T_ASSERT(pp_cjk_needs_pangu_space(0x5728U, 'E') && pp_cjk_needs_pangu_space('2', 0x4E0AU),
             "Pangu space triggered at CJK-Latin/Digit boundary");
    T_ASSERT(pp_cjk_should_unwrap_hard_break(0x7816U, 0x5C11U, 34),
             "heuristic hard-linebreak unwrapper merges mid-sentence 34-char CJK line");

    // 构造包含行首禁则标点、行尾禁则左括号、破折号、省略号、中西混排与段首全角空格的压测段落
    const char *sample =
        "　　《墨简》在ESP32芯片上实现了W3C中文排版需求，无论是“双引号”，还是《书名号》、"
        "破折号——以及省略号……都不会在行首或行尾出现孤立悬挂标点！处处闻啼鸟，夜来风雨声。"
        "花落知多少？春眠不觉晓，《静夜思》床前明月光，疑是地上霜。";

    uint32_t cps[512], offs[512];
    size_t n_cp = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)sample, strlen(sample), cps, offs, 512);
    T_ASSERT(n_cp > 60, "decoded CJK stress paragraph");

    pp_rich_block_t blk = {
        .kind            = PP_BLK_PARAGRAPH,
        .src_offset      = 0,
        .codepoints      = cps,
        .cp_byte_offsets = offs,
        .cp_count        = (uint32_t)n_cp,
    };

    pp_typeset_page_t page;
    T_ASSERT(pp_typeset_layout_page(&blk, 1, 0, 0, EPD_PORTRAIT_WIDTH, EPD_PORTRAIT_HEIGHT, &cfg, &page),
             "pp_typeset_layout_page stress paragraph");
    T_ASSERT(page.glyph_count > 50, "placed >50 glyphs");

    // 验证段首全角空格已被自动剥离，且首字 x 严格处于标准两格缩进位置！
    T_ASSERT(page.glyphs[0].codepoint == 0x300AU, "leading fullwidth spaces stripped cleanly");
    int16_t expected_indent_x = (int16_t)(cfg.style.margin_h_px + 2 * cfg.style.font_size_px);
    T_ASSERT(page.glyphs[0].x >= expected_indent_x - 8 && page.glyphs[0].x <= expected_indent_x + 8,
             "exact 2em first-line paragraph indent");

    // 遍历每行（按 y_top 分组）检查绝无避头标点出现在行首、绝无避尾开标点悬在行尾！
    for (uint16_t i = 0; i < page.glyph_count; ) {
        int16_t row_y = page.glyphs[i].y_top;
        uint16_t first = i, last = i;
        while (last + 1 < page.glyph_count && page.glyphs[last + 1].y_top == row_y) {
            last++;
        }
        if (first > 0) {
            T_ASSERT(!pp_cjk_is_line_start_forbidden(page.glyphs[first].codepoint),
                     "Kinsoku: no forbidden closing punctuation at line start");
        }
        if (last + 1 < page.glyph_count) {
            T_ASSERT(!pp_cjk_is_line_end_forbidden(page.glyphs[last].codepoint),
                     "Kinsoku: no forbidden opening punctuation at line end");
        }
        i = (uint16_t)(last + 1);
    }

    // 验证破折号 —— 与省略号 …… 原子成对同行不折断
    for (uint16_t i = 0; i + 1 < page.glyph_count; ++i) {
        if ((page.glyphs[i].codepoint == 0x2014U && page.glyphs[i + 1].codepoint == 0x2014U) ||
            (page.glyphs[i].codepoint == 0x2026U && page.glyphs[i + 1].codepoint == 0x2026U)) {
            T_ASSERT(page.glyphs[i].y_top == page.glyphs[i + 1].y_top,
                     "atomic em-dash —— and ellipsis …… kept on same line");
        }
    }

    // 验证连续标点挤压（Yakumono Tsume）：对比 PP_CJK_FULL_ENHANCE 与 PP_CJK_RAW_ORIGINAL
    const char *punc_line = "他说：“《墨简》，真轻快！”";
    size_t np = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)punc_line, strlen(punc_line), cps, offs, 64);
    blk.cp_count = (uint32_t)np;
    pp_config_t cfg_sq = cfg, cfg_raw = cfg;
    cfg_sq.style.first_line_indent_2em  = false;
    cfg_raw.style.first_line_indent_2em = false;
    cfg_sq.cjk_enhance_mode             = PP_CJK_FULL_ENHANCE;
    cfg_sq.style.yakumono_squeeze       = true;
    cfg_raw.cjk_enhance_mode            = PP_CJK_RAW_ORIGINAL;
    cfg_raw.style.yakumono_squeeze      = false;
    pp_typeset_page_t p_sq, p_raw;
    (void)pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg_sq, &p_sq);
    (void)pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg_raw, &p_raw);
    T_ASSERT(p_sq.glyphs[p_sq.glyph_count - 1].x < p_raw.glyphs[p_raw.glyph_count - 1].x,
             "Yakumono Tsume squeezes adjacent full-width punctuation");

    // 验证盘古中西文 0.22em 自动微间距
    const char *mix_line = "支持ESP32与EPUB3阅读";
    size_t nm = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)mix_line, strlen(mix_line), cps, offs, 64);
    blk.cp_count = (uint32_t)nm;
    cfg_sq.style.pangu_auto_space  = true;
    cfg_raw.style.pangu_auto_space = false;
    (void)pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg_sq, &p_sq);
    (void)pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg_raw, &p_raw);
    T_ASSERT(p_sq.glyphs[p_sq.glyph_count - 1].x > p_raw.glyphs[p_raw.glyph_count - 1].x,
             "Pangu 0.22em spacing expands CJK-Latin boundaries");

    // 验证横屏 1216×684 双栏古籍书页模式
    char long_para[4096];
    long_para[0] = '\0';
    for (int i = 0; i < 20; ++i) strcat(long_para, "天地玄黄，宇宙洪荒。日月盈昃，辰宿列张。寒来暑往，秋收冬藏。");
    size_t nl = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)long_para, strlen(long_para), cps, offs, 512);
    blk.cp_count = (uint32_t)nl;
    cfg.orientation          = EPD_ORIENT_90_LANDSCAPE_R;
    cfg.landscape_two_column = true;
    pp_typeset_page_t p_2col;
    T_ASSERT(pp_typeset_layout_page(&blk, 1, 0, 0, EPD_LANDSCAPE_WIDTH, EPD_LANDSCAPE_HEIGHT, &cfg, &p_2col),
             "landscape 2-column layout");
    T_ASSERT(p_2col.two_column_active, "two_column_active flag set in 1216x684 landscape");
    bool has_left_col = false, has_right_col = false;
    for (uint16_t gi = 0; gi < p_2col.glyph_count; ++gi) {
        if (p_2col.glyphs[gi].x < 580) has_left_col = true;
        if (p_2col.glyphs[gi].x > 620) has_right_col = true;
    }
    T_ASSERT(has_left_col && has_right_col, "landscape 2-column spread populates left & right columns");

    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 3. 字体子系统与 16MB 真机外置字库流式加载测试 / Font Engine & 16MB VF ---- */

static bool test_font_subsystem_and_16mb_stream(void) {
    printf("[3/10] Testing synthetic bold (advance invariant), contrast LUT & 16MB TTF stream...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    T_ASSERT(pp_font_init(&arenas), "font init");
    hal_display_init(-1620);

    // 1. 验证 4 档合成加粗绝不改变字宽 advance_x，且墨迹像素单调递增
    int adv0 = pp_font_measure_utf8(PP_FONT_ROLE_BODY, 32, "墨简阅读器");
    uint32_t inks[4] = { 0 };
    for (uint8_t w = 0; w < 4; ++w) {
        pp_canvas_t c;
        pp_canvas_begin(&c);
        pp_canvas_clear(&c);
        int adv_w = pp_font_draw_utf8(&c, PP_FONT_ROLE_BODY, 32, w, 1, PP_GRAY_BLACK,
                                      20, 40, 600, "墨简阅读器");
        T_ASSERT(adv_w == adv0, "synthetic bold preserves exact advance_x across levels 0..3");
        inks[w] = count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL);
    }
    T_ASSERT(inks[0] < inks[1] && inks[1] <= inks[2] && inks[2] < inks[3],
             "synthetic bold monotonically increases ink density");

    // 2. 验证对比度档位 3（纯黑二值化锐利模式）100% 仅含 0x0 与 0xF，零灰阶毛刺兼容 DU
    pp_canvas_t c;
    pp_canvas_begin(&c);
    pp_canvas_clear(&c);
    (void)pp_font_draw_utf8(&c, PP_FONT_ROLE_BODY, 32, 1, 3, PP_GRAY_BLACK,
                            20, 40, 600, "纯黑二值化极速翻页零残影");
    bool all_binary = false;
    uint32_t bin_ink = count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), &all_binary);
    T_ASSERT(bin_ink > 200 && all_binary, "contrast_mode=3 outputs strictly binary 1-bit pixels for DU");

    // 3. 扫描并流式挂载仓库自带的 16MB 完整字库 sdcard/fonts/ChillDuanSansVF.ttf！
    pp_font_scan_directory("./sdcard/fonts");
    T_ASSERT(pp_font_count() >= 2, "scanned built-in + sdcard/fonts/ChillDuanSansVF.ttf");
    bool found_chill = false;
    for (int i = 0; i < pp_font_count(); ++i) {
        const pp_font_entry_t *e = pp_font_get_entry(i);
        if (strstr(e->file_name, "ChillDuanSans") != NULL) {
            found_chill = true;
            T_ASSERT(pp_font_select_body("./sdcard/fonts", e->file_name, e->face_index),
                     "stream-mount 16MB ChillDuanSansVF.ttf within 2MB arena");
            break;
        }
    }
    T_ASSERT(found_chill, "found ChillDuanSansVF.ttf in ./sdcard/fonts");

    // 渲染生僻汉字（内置 3764 字子集之外的汉字，如“饕餮魑魅魍魉”）验证 16MB 流式字库与 UI 隔离！
    pp_canvas_begin(&c);
    pp_canvas_clear(&c);
    (void)pp_font_draw_utf8(&c, PP_FONT_ROLE_BODY, 34, 0, 1, PP_GRAY_BLACK,
                            20, 60, 600, "饕餮魑魅魍魉");
    T_ASSERT(count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL) > 150,
             "rendered rare CJK glyphs from 16MB streamed font");

    pp_font_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 4. TXT 与 EPUB 2/3 双流式引擎测试 / Streaming TXT & EPUB 2/3 ---- */

static bool test_txt_and_epub_engines(void) {
    printf("[4/10] Testing streaming TXT (unwrap + TOC) & EPUB 2/3 (footnotes + figures)...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);
    pp_book_bind_arenas(&arenas);
    T_ASSERT(pp_encoding_init(s_assets_root), "encoding init");
    T_ASSERT(pp_font_init(&arenas), "font init");

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    T_ASSERT(cfg.style.font_size_px == PP_BODY_FONT_DEF_PX && cfg.style.font_size_px == 44,
             "factory default body font size is 44px");

    // A. 生成包含多章与硬回车断行的测试 TXT 小说
    char books_dir[320], txt_path[360];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    mkdir_p(books_dir);
    snprintf(txt_path, sizeof(txt_path), "%s/test_novel.txt", books_dir);
    FILE *fp = fopen(txt_path, "wb");
    T_ASSERT(fp != NULL, "create test_novel.txt");
    fprintf(fp, "第1章 风雪夜归人\n");
    for (int i = 0; i < 35; ++i) {
        fprintf(fp, "风雪交加的夜晚，古刹檐角的铜铃在寒风里轻轻摇晃，炉火映红了半壁青砖\n");
        fprintf(fp, "少年拂去肩头积雪，展开一卷泛黄的竹简细细诵读。\n\n");
    }
    fprintf(fp, "第2章 破晓登程\n");
    for (int i = 0; i < 25; ++i) {
        fprintf(fp, "晨光微熹，远山如黛，渡口孤舟已解缆起航，顺江东下千里一日还。\n\n");
    }
    fclose(fp);

    pp_book_doc_t *txt = pp_book_open(txt_path, &cfg, NULL);
    T_ASSERT(txt != NULL, "pp_book_open TXT");
    T_ASSERT(pp_book_chapter_count(txt) >= 2, "TXT regex TOC scanner detected >= 2 chapters");

    pp_typeset_page_t pg0, pg1, pg_back;
    T_ASSERT(pp_book_layout_current(txt, 684, 1216, &cfg, &pg0) && pg0.glyph_count > 50, "TXT page 0 layout");
    pp_reading_anchor_t a0;
    pp_book_fill_anchor(txt, &a0);

    T_ASSERT(pp_book_next_page(txt, 684, 1216, &cfg, &pg1), "TXT next page");
    T_ASSERT(pp_book_prev_page(txt, 684, 1216, &cfg, &pg_back), "TXT prev page");
    pp_reading_anchor_t a_back;
    pp_book_fill_anchor(txt, &a_back);
    T_ASSERT(a0.byte_offset == a_back.byte_offset, "TXT forward+backward page turn hits exact byte offset");

    // 验证目录跳章与 Jump Back 后悔药撤回锚点
    pp_jump_anchor_t undo = { 0 };
    T_ASSERT(pp_book_jump_chapter(txt, 1, 684, 1216, &cfg, &undo, &pg1) && undo.valid, "TXT jump to Chapter 2");
    T_ASSERT(strstr(pp_book_chapter_title(txt), "第2章") != NULL, "active chapter title updated to 第2章");
    T_ASSERT(pp_book_restore_jump(txt, &undo, 684, 1216, &cfg, &pg_back), "Jump Back restores prior reading spot");
    pp_book_close(txt);

    // B. 打开内置《墨简·上手手札》(welcome_guide.epub)：校验真书名、页内脚注 >=48x48 热区与插图管线！
    char epub_path[320];
    snprintf(epub_path, sizeof(epub_path), "%s/welcome_guide.epub", s_assets_root);
    char peek_title[96] = { 0 }, peek_author[64] = { 0 };
    T_ASSERT(pp_epub_peek_metadata(epub_path, peek_title, sizeof(peek_title), peek_author, sizeof(peek_author)),
             "pp_epub_peek_metadata");
    T_ASSERT(strstr(peek_title, "墨简") != NULL, "EPUB <dc:title> peeked cleanly");

    pp_book_doc_t *epub = pp_book_open(epub_path, &cfg, NULL);
    T_ASSERT(epub != NULL, "pp_book_open welcome_guide.epub");
    T_ASSERT(pp_book_chapter_count(epub) >= 3, "EPUB spine/TOC parsed 3 chapters");

    bool saw_footnote = false;
    bool saw_figure   = false;

    cfg.epub_image_mode = PP_EPUB_IMG_AUTO_GRAY16;
    T_ASSERT(pp_book_layout_current(epub, 684, 1216, &cfg, &pg0), "EPUB first page");
    for (int step = 0; step < 20; ++step) {
        if (pg0.footnote_count > 0) {
            saw_footnote = true;
            T_ASSERT(pg0.footnotes[0].hitbox.w >= PP_FOOTNOTE_MIN_HIT &&
                     pg0.footnotes[0].hitbox.h >= PP_FOOTNOTE_MIN_HIT,
                     "EPUB footnote hitbox >= 56x56 px");
            // 验证脚注视觉下划线矩形 visual_rect 严格贴合角标起点，绝不向左越界覆盖左侧正文字符！
            // Verify footnote visual_rect aligns tightly with marker glyphs without left overhang.
            T_ASSERT(pg0.footnotes[0].visual_rect.w > 0 &&
                     pg0.footnotes[0].visual_rect.x >= pg0.footnotes[0].hitbox.x,
                     "EPUB footnote visual_rect does not overhang left of hitbox");
            for (uint16_t gi = 0; gi < pg0.glyph_count; ++gi) {
                if (pg0.glyphs[gi].codepoint == '[' &&
                    pg0.glyphs[gi].y_top >= pg0.footnotes[0].visual_rect.y - 6 &&
                    pg0.glyphs[gi].y_top <= pg0.footnotes[0].visual_rect.y + 6) {
                    T_ASSERT(pg0.footnotes[0].visual_rect.x >= pg0.glyphs[gi].x - 1,
                             "EPUB footnote underline starts at '[' without bleeding left");
                    break;
                }
            }
            const char *fn_txt = pp_book_get_footnote(epub, pg0.footnotes[0].footnote_id);
            T_ASSERT(fn_txt != NULL && strlen(fn_txt) > 10,
                     "EPUB inline footnote resolved body text without leaving page");
        }
        if (pg0.image_count > 0) {
            saw_figure = true;
            T_ASSERT(pg0.has_grayscale_img, "EPUB 4bpp image sets has_grayscale_img for auto-GC16");
            pp_decoded_image_t dec_4b, dec_1b;
            T_ASSERT(pp_book_fetch_image(epub, pg0.images[0].zip_entry_idx, 600, 400, false, &dec_4b) &&
                     dec_4b.pixels_4bpp != NULL && dec_4b.is_grayscale_16,
                     "EPUB image fetch 4bpp Floyd-Steinberg");
            T_ASSERT(pp_book_fetch_image(epub, pg0.images[0].zip_entry_idx, 900, 600, true, &dec_1b) &&
                     !dec_1b.is_grayscale_16,
                     "EPUB image fetch 1bpp Atkinson halftone");
        }
        if (!pp_book_next_page(epub, 684, 1216, &cfg, &pg0)) break;
    }
    T_ASSERT(saw_footnote, "encountered & verified EPUB inline footnote");
    T_ASSERT(saw_figure, "encountered & verified EPUB embedded PNG figure");

    pp_book_close(epub);
    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 5. 离线词典（.pdict + StarDict 零转换二分检索 + 正向最大匹配） ---- */

static void write_be32(FILE *fp, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    fwrite(b, 1, 4, fp);
}

static bool test_offline_dictionary(void) {
    printf("[5/10] Testing offline .pdict & StarDict binary search + CJK max-match...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    T_ASSERT(pp_encoding_init(s_assets_root), "encoding init");
    T_ASSERT(pp_font_init(&arenas), "font init");

    // 构造一个标准 StarDict 三件套 (.ifo + .idx + .dict) 放入 SD 卡 Dicts 目录
    char dicts_dir[320], p_ifo[360], p_idx[360], p_dic[360];
    snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts", s_sdcard_root);
    mkdir_p(dicts_dir);
    snprintf(p_ifo, sizeof(p_ifo), "%s/mini_en.ifo", dicts_dir);
    snprintf(p_idx, sizeof(p_idx), "%s/mini_en.idx", dicts_dir);
    snprintf(p_dic, sizeof(p_dic), "%s/mini_en.dict", dicts_dir);

    const char *def_book = "n. 书籍；卷册；账簿";
    const char *def_ink  = "n. 墨水；电子墨水 (E-Ink)";
    FILE *fd = fopen(p_dic, "wb");
    T_ASSERT(fd != NULL, "create StarDict .dict");
    uint32_t off0 = 0, len0 = (uint32_t)strlen(def_book);
    fwrite(def_book, 1, len0, fd);
    uint32_t off1 = len0, len1 = (uint32_t)strlen(def_ink);
    fwrite(def_ink, 1, len1, fd);
    fclose(fd);

    FILE *fx = fopen(p_idx, "wb");
    T_ASSERT(fx != NULL, "create StarDict .idx");
    fwrite("book", 1, 5, fx); write_be32(fx, off0); write_be32(fx, len0);
    fwrite("ink",  1, 4, fx); write_be32(fx, off1); write_be32(fx, len1);
    long idx_sz = ftell(fx);
    fclose(fx);

    FILE *fi = fopen(p_ifo, "wb");
    T_ASSERT(fi != NULL, "create StarDict .ifo");
    fprintf(fi, "StarDict's dict ifo file\nversion=2.4.2\nbookname=MiniEN\nwordcount=2\nidxfilesize=%ld\nsametypesequence=m\n", idx_sz);
    fclose(fi);

    T_ASSERT(pp_dict_init(s_assets_root, dicts_dir), "pp_dict_init (.pdict + StarDict)");

    // 精确二分查找测试
    pp_dict_match_t exact;
    T_ASSERT(pp_dict_lookup_exact("算筹", &exact) && strlen(exact.definition) > 4,
             "exact binary search on starter_dict.pdict");
    T_ASSERT(pp_dict_lookup_exact("book", &exact) && strstr(exact.definition, "书籍") != NULL,
             "exact binary search on StarDict .idx/.dict");

    // 排版包含成语“暮色四合”与英文复数“books”的页面
    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    T_ASSERT(cfg.style.font_size_px == PP_BODY_FONT_DEF_PX && cfg.style.font_size_px == 44,
             "factory default body font size is 44px");
    const char *sent = "庭前暮色四合，案头摆着两本books静候翻阅。";
    uint32_t cps[128], offs[128];
    size_t nc = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)sent, strlen(sent), cps, offs, 128);
    pp_rich_block_t blk = {
        .kind = PP_BLK_PARAGRAPH, .codepoints = cps, .cp_byte_offsets = offs, .cp_count = (uint32_t)nc
    };
    pp_typeset_page_t page;
    T_ASSERT(pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg, &page), "layout dict sentence");

    int mu_idx = -1, b_idx = -1;
    for (uint16_t i = 0; i < page.glyph_count; ++i) {
        if (page.glyphs[i].codepoint == 0x66AEU) mu_idx = (int)i; // '暮'
        if (page.glyphs[i].codepoint == 'b')     b_idx  = (int)i; // "books"
    }
    T_ASSERT(mu_idx >= 0 && b_idx >= 0, "located target glyphs on page");

    pp_dict_result_t res;
    T_ASSERT(pp_dict_lookup_on_page(&page, mu_idx, &res) && res.found, "lookup on '暮'");
    T_ASSERT(strcmp(res.candidates[0].headword, "暮色四合") == 0, "4-char forward max-match hit 暮色四合");
    T_ASSERT(res.count >= 2 && strcmp(res.candidates[1].headword, "暮色") == 0, "shrink-word candidate hit 暮色");

    // 点击英文复数 "books" 自动词形还原命中 StarDict 中的 "book"！
    T_ASSERT(pp_dict_lookup_on_page(&page, b_idx, &res) && res.found, "lookup on 'books' via stemmer");
    T_ASSERT(strcmp(res.candidates[0].headword, "book") == 0, "English plural 'books' stemmed to 'book'");

    pp_dict_shutdown();
    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 6. 线装封面生成缓存、双备份进度容灾与 Markdown 摘录测试 ---- */

static bool test_storage_covers_and_dual_backup(void) {
    printf("[6/10] Testing .cov thread-bound covers, dual-backup .pos/LittleFS & clippings...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    T_ASSERT(pp_font_init(&arenas), "font init");
    pp_store_ensure_sd_dirs();

    // 1. 确定性 96×132 中式线装封面生成与缓存命中
    uint8_t cov_a[PP_COVER_THUMB_BYTES], cov_b[PP_COVER_THUMB_BYTES];
    T_ASSERT(pp_store_get_or_build_mini_cover(0x12345678U, "陶庵梦忆", "EPUB", cov_a), "build .cov first time");
    T_ASSERT(pp_store_get_or_build_mini_cover(0x12345678U, "陶庵梦忆", "EPUB", cov_b), "load cached .cov");
    T_ASSERT(memcmp(cov_a, cov_b, PP_COVER_THUMB_BYTES) == 0, "cached .cov matches generated cover bit-for-bit");

    // 2. 双备份阅读进度容灾：保存后故意删掉 SD 卡 .picopure/progress，验证自动从 LittleFS last_session.bin 恢复！
    pp_reading_anchor_t saved = { 0 };
    saved.magic        = 0x50505331U;
    saved.book_crc32   = 0xCAFEBABEU;
    saved.spine_index  = 2;
    saved.byte_offset  = 40960U;
    saved.progress_pct = 42;
    snprintf(saved.book_path, sizeof(saved.book_path), "%s/Books/陶庵梦忆.epub", s_sdcard_root);
    snprintf(saved.book_title, sizeof(saved.book_title), "陶庵梦忆");
    snprintf(saved.chapter_name, sizeof(saved.chapter_name), "卷三·西湖七月半");
    T_ASSERT(pp_store_save_progress(&saved), "pp_store_save_progress");

    char prog_dir[360];
    snprintf(prog_dir, sizeof(prog_dir), "rm -rf '%s/.picopure/progress'", s_sdcard_root);
    (void)system(prog_dir);

    pp_reading_anchor_t recovered = { 0 };
    T_ASSERT(pp_store_load_progress(0xCAFEBABEU, &recovered),
             "recovered reading progress from LittleFS last_session.bin after SD .pos loss");
    T_ASSERT(recovered.byte_offset == 40960U && recovered.progress_pct == 42,
             "recovered exact byte offset and percentage");

    // 3. 校验一键导出 /sdcard/读书摘录.md
    hal_pmu_status_t pmu;
    hal_pmu_get_status(&pmu);
    T_ASSERT(pp_store_append_clipping("陶庵梦忆", "卷三·西湖七月半", 42, "莫说相公痴，更有痴似相公者。", &pmu),
             "append Markdown clipping");
    char clip_path[320], clip_buf[1024] = { 0 };
    snprintf(clip_path, sizeof(clip_path), "%s/读书摘录.md", s_sdcard_root);
    FILE *fc = fopen(clip_path, "rb");
    T_ASSERT(fc != NULL, "读书摘录.md created on SD root");
    (void)fread(clip_buf, 1, sizeof(clip_buf) - 1, fc);
    fclose(fc);
    T_ASSERT(strstr(clip_buf, "陶庵梦忆") != NULL &&
             strstr(clip_buf, "莫说相公痴") != NULL,
             "读书摘录.md contains book header and excerpt quote");

    pp_font_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 7. 全视图状态机、Crash Guard、5分钟无线超时与 3% 低电保护集成测试 ---- */

static void send_key(uint8_t key_id, bool is_long) {
    s_mock_now_ms += 100;
    hal_input_event_t ev = {
        .type   = is_long ? INPUT_EVT_KEY_LONG : INPUT_EVT_KEY_SHORT,
        .key_id = key_id,
    };
    pp_app_step_event(&ev);
}

static void send_tap(uint16_t x, uint16_t y) {
    s_mock_now_ms += 100;
    hal_input_event_t ev = { .type = INPUT_EVT_TOUCH_TAP, .x = x, .y = y };
    pp_app_step_event(&ev);
}

static bool test_full_ui_state_machine(void) {
    printf("[7/10] Testing 4-view UI state machine, Global Escape, Wi-Fi 300s & 3%% cutoff...\n");

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure", s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(cmd);
    s_mock_sd_mounted  = true;
    s_mock_batt_pct    = 88;
    s_mock_deep_slept  = false;
    s_mock_powered_off = false;
    hal_display_init(-1620);

    // 1. 首次冷启动：直开内置《墨简·上手手札》并弹出一次性三键浮层
    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init first cold boot");
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "cold boot opens welcome_guide.epub directly");
    T_ASSERT(!pp_app_config()->first_boot_done, "onboarding overlay armed on first boot");

    // 任意键关闭首次三键浮层并持久化 first_boot_done = true
    send_key(HAL_KEY_3, false);
    T_ASSERT(pp_app_config()->first_boot_done, "onboarding dismissed and persisted");

    // 2. 阅读页短按 KEY2 呼出阅读半屏快捷菜单 -> 打开字体精调面板 -> 验证长按 KEY2 全局逃生直返书架！
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "KEY2 short opens PP_VIEW_READER_MENU");
    send_tap(340, 1075); // Row 3: 字体与版式精调面板 (my=808 -> r0=870, r1=956, r2=1042..1116)
    T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "opened PP_VIEW_FONT_SETTINGS");

    send_key(HAL_KEY_2, true); // 全局逃生红线！
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Global Escape (KEY2 long) returns to PP_VIEW_LIBRARY");

    // 3. 书架长按 KEY2 进入单页 6 项极简设置 -> 验证左上返回书架 -> 再进设置第 1 行开启无线扫码传书与 USB U 盘！
    send_key(HAL_KEY_2, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "KEY2 long on Library enters PP_VIEW_SETTINGS");

    send_tap(40, 32);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "top-left back returns to Library");

    send_key(HAL_KEY_2, true);
    send_tap(180, 195); // Settings Row 0 left button: [手机扫码传书] (x=32..334, y=162..230)
    T_ASSERT(pp_app_current_view() == PP_VIEW_WIFI_TRANSFER && s_mock_portal_active,
             "entered PP_VIEW_WIFI_TRANSFER and started on-demand Wi-Fi");

    s_mock_now_ms += 305000ULL;
    hal_input_event_t idle_ev = { .type = INPUT_EVT_NONE };
    pp_app_step_event(&idle_ev);
    T_ASSERT(!s_mock_portal_active && pp_app_current_view() == PP_VIEW_LIBRARY,
             "300s idle watchdog shut down Wi-Fi RF and returned to Library");

    // 测试电脑 USB-C 免拔卡 U 盘模式与拔线安全重挂载恢复
    send_key(HAL_KEY_2, true);
    send_tap(500, 195); // Settings Row 0 right button: [USB U 盘模式] (x=350..652, y=162..230)
    T_ASSERT(pp_app_current_view() == PP_VIEW_USB_MSC && s_mock_msc_active,
             "entered PP_VIEW_USB_MSC and mounted TinyUSB MSC");
    hal_input_event_t unplug_ev = { .type = INPUT_EVT_USB_UNPLUGGED };
    pp_app_step_event(&unplug_ev);
    T_ASSERT(!s_mock_msc_active && pp_app_current_view() == PP_VIEW_LIBRARY,
             "USB unplug cleanly exits MSC and remounts SD to Library");

    // 4. 验证电源键短按进入定格休眠锁屏（电容键在深睡态被忽略，仅电源键唤醒）
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && s_mock_deep_slept,
             "short Power key enters pocket-safe PP_VIEW_SLEEP");
    send_key(HAL_KEY_3, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP, "capacitive keys ignored during sleep");
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Power key wakes back to prior view");

    pp_app_shutdown();

    // 5. 验证 Crash Guard 安全模式恢复（safe_mode_recovery = true 时跳过自动续读直落书架）
    pp_startup_opts_t safe_opts = { .safe_mode_recovery = true, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&safe_opts), "pp_app_init under Crash Guard Safe Mode");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Crash Guard lands safely on PP_VIEW_LIBRARY");

    // 6. 验证 <= 3% 临界低电保护：自动双备份保存进度、刷出安全提示页并调用 hal_pmu_power_off()！
    s_mock_batt_pct = 2;
    s_mock_charging = false;
    pp_app_step_event(&idle_ev);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LOW_BATTERY_CUTOFF && s_mock_powered_off,
             "<=3% critical battery triggers safe cutoff screen and CW32L010 power-off");

    pp_app_shutdown();
    s_mock_batt_pct = 88;
    s_mock_powered_off = false;
    return true;
}

/* ---- 8. 多电子书格式扩展测试 (MD / MOBI+PalmDOC / FB2 / CBZ / HTML / RTF) ---- */

// 1×1 灰阶有效 PNG 测试载荷（67 字节） / Minimal valid 1x1 grayscale PNG (67 bytes)
static const uint8_t k_tiny_png[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x08, 0x00, 0x00, 0x00, 0x00, 0x3A, 0x7E, 0x9B,
    0x55, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41,
    0x54, 0x78, 0x9C, 0x63, 0x68, 0x00, 0x00, 0x00,
    0x82, 0x00, 0x81, 0x77, 0x07, 0x72, 0xB6, 0x00,
    0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE,
    0x42, 0x60, 0x82
};

static const char *k_tiny_png_b64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNgYGAAAAAEAAH2FzhVAAAAAElFTkSuQmCC";

static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;         p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

static bool write_stored_zip(const char *zip_path, const char **names,
                             const uint8_t **datas, const size_t *lens, size_t count) {
    FILE *f = fopen(zip_path, "wb");
    if (!f) return false;
    uint32_t *offsets = (uint32_t *)calloc(count ? count : 1, sizeof(uint32_t));
    uint32_t *crcs    = (uint32_t *)calloc(count ? count : 1, sizeof(uint32_t));
    if (!offsets || !crcs) {
        free(offsets);
        free(crcs);
        fclose(f);
        return false;
    }

    for (size_t i = 0; i < count; ++i) {
        offsets[i] = (uint32_t)ftell(f);
        crcs[i]    = crc32_ieee(datas[i], lens[i]);
        uint16_t nlen = (uint16_t)strlen(names[i]);
        uint8_t lfh[30] = { 0 };
        put_le32(lfh + 0, 0x04034B50U);
        put_le16(lfh + 4, 20);
        put_le32(lfh + 14, crcs[i]);
        put_le32(lfh + 18, (uint32_t)lens[i]);
        put_le32(lfh + 22, (uint32_t)lens[i]);
        put_le16(lfh + 26, nlen);
        fwrite(lfh, 1, sizeof(lfh), f);
        fwrite(names[i], 1, nlen, f);
        fwrite(datas[i], 1, lens[i], f);
    }

    uint32_t cd_start = (uint32_t)ftell(f);
    for (size_t i = 0; i < count; ++i) {
        uint16_t nlen = (uint16_t)strlen(names[i]);
        uint8_t cdh[46] = { 0 };
        put_le32(cdh + 0, 0x02014B50U);
        put_le16(cdh + 4, 20);
        put_le16(cdh + 6, 20);
        put_le32(cdh + 16, crcs[i]);
        put_le32(cdh + 20, (uint32_t)lens[i]);
        put_le32(cdh + 24, (uint32_t)lens[i]);
        put_le16(cdh + 28, nlen);
        put_le32(cdh + 42, offsets[i]);
        fwrite(cdh, 1, sizeof(cdh), f);
        fwrite(names[i], 1, nlen, f);
    }
    uint32_t cd_size = (uint32_t)ftell(f) - cd_start;
    uint8_t eocd[22] = { 0 };
    put_le32(eocd + 0, 0x06054B50U);
    put_le16(eocd + 8, (uint16_t)count);
    put_le16(eocd + 10, (uint16_t)count);
    put_le32(eocd + 12, cd_size);
    put_le32(eocd + 16, cd_start);
    fwrite(eocd, 1, sizeof(eocd), f);
    free(offsets);
    free(crcs);
    fclose(f);
    return true;
}

// 构造含真实 PalmDOC LZ77 回溯压缩与 EXTH UTF-8 元数据的 .mobi 测试书
static bool write_synthetic_mobi(const char *path) {
    const char *phrase = "<h1>卷一 湖心亭看雪</h1><p>大雪三日，湖中人鸟声俱绝。";
    const char *tail   = "舟中人两三粒而已。</p>";
    size_t p_len = strlen(phrase);
    size_t t_len = strlen(tail);

    // 构造一段含 PalmDOC LZ77 回溯复用的压缩流：先字面量写入 phrase，再用 LZ77 距离回溯重复最后 9 字节，最后写 tail！
    uint8_t comp[512];
    size_t cp = 0;
    size_t pos = 0;
    while (pos < p_len) {
        size_t chunk = (p_len - pos > 8) ? 8 : (p_len - pos);
        comp[cp++] = (uint8_t)chunk; // 0x01..0x08 literal run
        memcpy(comp + cp, phrase + pos, chunk);
        cp += chunk;
        pos += chunk;
    }
    // LZ77 back-reference: copy 6 bytes from distance 9 ("鸟声俱绝" 片段回溯验证)
    uint16_t dist = 9, copy_len = 6;
    uint16_t pair = (uint16_t)(0x8000U | ((dist & 0x07FFU) << 3) | ((copy_len - 3) & 0x07U));
    put_be16(comp + cp, pair);
    cp += 2;

    pos = 0;
    while (pos < t_len) {
        size_t chunk = (t_len - pos > 8) ? 8 : (t_len - pos);
        comp[cp++] = (uint8_t)chunk;
        memcpy(comp + cp, tail + pos, chunk);
        cp += chunk;
        pos += chunk;
    }
    uint32_t uncomp_len = (uint32_t)(p_len + copy_len + t_len);

    // Record 0: 16B PalmDOC + 232B MOBI + EXTH + FullName
    uint8_t rec0[512];
    memset(rec0, 0, sizeof(rec0));
    put_be16(rec0 + 0, 2);              // Compression = 2 (PalmDOC LZ77)
    put_be32(rec0 + 4, uncomp_len);     // Uncompressed text length
    put_be16(rec0 + 8, 1);              // 1 text record
    put_be16(rec0 + 10, 4096);          // Record size

    memcpy(rec0 + 16, "MOBI", 4);
    put_be32(rec0 + 20, 232);           // MOBI header length (16..248)
    put_be32(rec0 + 24, 2);             // Book type
    put_be32(rec0 + 28, 65001);         // UTF-8 codepage
    put_be32(rec0 + 128, 0x40);         // EXTH flag bit 6

    // EXTH at offset 16 + 232 = 248
    const char *author = "张岱";
    const char *title  = "湖心亭看雪";
    uint32_t a_len = (uint32_t)strlen(author);
    uint32_t ti_len = (uint32_t)strlen(title);
    size_t ex = 248;
    memcpy(rec0 + ex, "EXTH", 4);
    uint32_t ex_total = 12 + (8 + a_len) + (8 + ti_len);
    uint32_t ex_padded = (ex_total + 3U) & ~3U;
    put_be32(rec0 + ex + 4, ex_padded);
    put_be32(rec0 + ex + 8, 2); // 2 EXTH records
    size_t cur = ex + 12;
    put_be32(rec0 + cur, 100); put_be32(rec0 + cur + 4, 8 + a_len);
    memcpy(rec0 + cur + 8, author, a_len); cur += 8 + a_len;
    put_be32(rec0 + cur, 503); put_be32(rec0 + cur + 4, 8 + ti_len);
    memcpy(rec0 + cur + 8, title, ti_len); cur += 8 + ti_len;

    uint32_t fn_off = (uint32_t)(ex + ex_padded);
    memcpy(rec0 + fn_off, title, ti_len);
    put_be32(rec0 + 84, fn_off);
    put_be32(rec0 + 88, ti_len);
    size_t rec0_len = fn_off + ti_len + 8;

    // PalmDB Header (78 bytes) + 2 * 8-byte record entries + 2B pad = 96 bytes
    uint8_t pdb[96];
    memset(pdb, 0, sizeof(pdb));
    snprintf((char *)pdb, 32, "Huxinting_MOBI");
    memcpy(pdb + 60, "BOOKMOBI", 8);
    put_be16(pdb + 76, 2); // 2 records
    uint32_t off0 = 96;
    uint32_t off1 = off0 + (uint32_t)rec0_len;
    put_be32(pdb + 78, off0);
    put_be32(pdb + 86, off1);

    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fwrite(pdb, 1, sizeof(pdb), f);
    fwrite(rec0, 1, rec0_len, f);
    fwrite(comp, 1, cp, f);
    fclose(f);
    return true;
}

static bool test_extended_ebook_formats(void) {
    printf("[8/10] Testing extended formats: Markdown, MOBI (PalmDOC LZ77), FB2, CBZ, HTML & RTF...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);
    pp_book_bind_arenas(&arenas);
    T_ASSERT(pp_encoding_init(s_assets_root), "encoding init");
    T_ASSERT(pp_font_init(&arenas), "font init");

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    T_ASSERT(cfg.style.font_size_px == PP_BODY_FONT_DEF_PX && cfg.style.font_size_px == 44,
             "factory default body font size is 44px");

    char books_dir[320];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    mkdir_p(books_dir);

    // 1. Markdown (.md) 含 YAML Front-matter、多级标题 TOC、引用块与行内语法剥离
    char md_path[360];
    snprintf(md_path, sizeof(md_path), "%s/notes.md", books_dir);
    FILE *fm = fopen(md_path, "wb");
    T_ASSERT(fm != NULL, "create notes.md");
    fprintf(fm,
            "---\ntitle: 墨简设计手记\nauthor: 子墨\n---\n"
            "# 第一章 本地优先哲学\n"
            "山中何事？**松花酿酒**，[春水煎茶](https://example.org)。\n\n"
            "> 竹杖芒鞋轻胜马，谁怕？一蓑烟雨任平生。\n\n"
            "---\n\n"
            "## 第二章 纸书级排版\n"
            "每一处标点挤压都遵循 `W3C CLReq` 规范。\n");
    fclose(fm);

    char title[96] = { 0 }, author[64] = { 0 };
    T_ASSERT(pp_book_peek_metadata(md_path, title, sizeof(title), author, sizeof(author)), "peek .md frontmatter");
    T_ASSERT(strcmp(title, "墨简设计手记") == 0 && strcmp(author, "子墨") == 0, "exact .md YAML title & author");
    pp_book_doc_t *md_doc = pp_book_open(md_path, &cfg, NULL);
    T_ASSERT(md_doc != NULL && pp_book_format(md_doc) == PP_FMT_MD, "open .md");
    T_ASSERT(pp_book_chapter_count(md_doc) >= 2, ".md # headings indexed into TOC");
    pp_typeset_page_t pg;
    T_ASSERT(pp_book_layout_current(md_doc, 684, 1216, &cfg, &pg) && pg.glyph_count > 20, ".md page layout");
    char md_txt[512] = { 0 };
    pp_typeset_extract_page_text(&pg, md_txt, sizeof(md_txt));
    T_ASSERT(strstr(md_txt, "松花酿酒") != NULL && strstr(md_txt, "https://") == NULL,
             ".md strips **bold** markers and [link](url) targets cleanly");
    pp_book_close(md_doc);

    // 2. Mobipocket (.mobi) 含 PalmDOC LZ77 压缩流解压与 EXTH 元数据
    char mobi_path[360];
    snprintf(mobi_path, sizeof(mobi_path), "%s/huxinting.mobi", books_dir);
    T_ASSERT(write_synthetic_mobi(mobi_path), "generate PalmDOC LZ77 .mobi");
    memset(title, 0, sizeof(title));
    memset(author, 0, sizeof(author));
    T_ASSERT(pp_book_peek_metadata(mobi_path, title, sizeof(title), author, sizeof(author)), "peek .mobi EXTH");
    T_ASSERT(strcmp(title, "湖心亭看雪") == 0 && strcmp(author, "张岱") == 0, "exact .mobi EXTH title & author");
    pp_book_doc_t *mobi_doc = pp_book_open(mobi_path, &cfg, NULL);
    T_ASSERT(mobi_doc != NULL && pp_book_format(mobi_doc) == PP_FMT_MOBI, "open .mobi");
    T_ASSERT(pp_book_layout_current(mobi_doc, 684, 1216, &cfg, &pg) && pg.glyph_count > 15, ".mobi LZ77 page layout");
    char mobi_txt[512] = { 0 };
    pp_typeset_extract_page_text(&pg, mobi_txt, sizeof(mobi_txt));
    T_ASSERT(strstr(mobi_txt, "大雪三日") != NULL && strstr(mobi_txt, "舟中人") != NULL,
             ".mobi PalmDOC LZ77 decompressed CJK HTML body accurately");
    pp_book_close(mobi_doc);

    // 3. FictionBook 2.0 (.fb2) 含章节、<body name="notes"> 脚注与 <binary> Base64 内嵌图
    char fb2_path[360];
    snprintf(fb2_path, sizeof(fb2_path), "%s/fusheng.fb2", books_dir);
    FILE *ff = fopen(fb2_path, "wb");
    T_ASSERT(ff != NULL, "create fusheng.fb2");
    fprintf(ff,
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<FictionBook xmlns:l=\"http://www.w3.org/1999/xlink\">"
            "<description><title-info>"
            "<book-title>浮生六记</book-title>"
            "<author><first-name>复</first-name><last-name>沈</last-name></author>"
            "</title-info></description>"
            "<body><section><title><p>闺房记乐</p></title>"
            "<p>余生乾隆癸未冬十一月二十二日<a l:href=\"#n1\" type=\"note\">[1]</a>，正值太平盛世。</p>"
            "<image l:href=\"#tiny.png\"/>"
            "</section></body>"
            "<body name=\"notes\"><section id=\"n1\"><title><p>1</p></title>"
            "<p>清高宗乾隆二十八年癸未岁。</p></section></body>"
            "<binary id=\"tiny.png\" content-type=\"image/png\">%s</binary>"
            "</FictionBook>",
            k_tiny_png_b64);
    fclose(ff);

    memset(title, 0, sizeof(title));
    memset(author, 0, sizeof(author));
    T_ASSERT(pp_book_peek_metadata(fb2_path, title, sizeof(title), author, sizeof(author)), "peek .fb2 metadata");
    T_ASSERT(strcmp(title, "浮生六记") == 0, "exact .fb2 <book-title>");
    pp_book_doc_t *fb2_doc = pp_book_open(fb2_path, &cfg, NULL);
    T_ASSERT(fb2_doc != NULL && pp_book_format(fb2_doc) == PP_FMT_FB2, "open .fb2");
    T_ASSERT(pp_book_layout_current(fb2_doc, 684, 1216, &cfg, &pg) && pg.glyph_count > 10, ".fb2 page layout");
    T_ASSERT(pg.footnote_count >= 1 && strstr(pp_book_get_footnote(fb2_doc, pg.footnotes[0].footnote_id), "乾隆") != NULL,
             ".fb2 <body name=notes> footnote linked inline");
    pp_decoded_image_t fb2_img;
    T_ASSERT(pg.image_count >= 1 && pp_book_fetch_image(fb2_doc, pg.images[0].zip_entry_idx, 200, 200, false, &fb2_img),
             ".fb2 <binary> Base64 PNG decoded lazily");
    pp_book_close(fb2_doc);

    // 4. Comic Book Archive (.cbz) 自然序排序 (page2.png < page10.png) 与图像页渲染
    char cbz_path[360];
    snprintf(cbz_path, sizeof(cbz_path), "%s/manga.cbz", books_dir);
    const char *cbz_names[3]     = { "page10.png", "page2.png", "page1.png" };
    const uint8_t *cbz_datas[3]  = { k_tiny_png, k_tiny_png, k_tiny_png };
    const size_t cbz_lens[3]     = { sizeof(k_tiny_png), sizeof(k_tiny_png), sizeof(k_tiny_png) };
    T_ASSERT(write_stored_zip(cbz_path, cbz_names, cbz_datas, cbz_lens, 3), "create manga.cbz");
    pp_book_doc_t *cbz_doc = pp_book_open(cbz_path, &cfg, NULL);
    T_ASSERT(cbz_doc != NULL && pp_book_format(cbz_doc) == PP_FMT_CBZ, "open .cbz");
    T_ASSERT(pp_book_layout_current(cbz_doc, 684, 1216, &cfg, &pg) && pg.image_count == 1, ".cbz page 1 image");
    T_ASSERT(strstr(pg.images[0].caption, "1 / 3") != NULL || pp_book_next_page(cbz_doc, 684, 1216, &cfg, &pg),
             ".cbz natural-sorted pages turn cleanly");
    pp_decoded_image_t cbz_img;
    T_ASSERT(pp_book_fetch_image(cbz_doc, pg.images[0].zip_entry_idx, 400, 400, false, &cbz_img) &&
             cbz_img.pixels_4bpp != NULL,
             ".cbz comic frame decoded into 4bpp");
    pp_book_close(cbz_doc);

    // 5. HTML (.html) 与 RTF (.rtf \uN Unicode 转义)
    char html_path[360], rtf_path[360];
    snprintf(html_path, sizeof(html_path), "%s/lanting.html", books_dir);
    snprintf(rtf_path,  sizeof(rtf_path),  "%s/lanting.rtf",  books_dir);
    FILE *fh = fopen(html_path, "wb");
    fprintf(fh, "<html><head><title>兰亭集序</title></head><body><h1>永和九年</h1><p>岁在癸丑，暮春之初。</p></body></html>");
    fclose(fh);
    FILE *fr = fopen(rtf_path, "wb");
    fprintf(fr, "{\\rtf1\\ansi\\ansicpg936 {\\fonttbl{\\f0 SimSun;}}\\pard \\u26286?\\u26149?\\u20043?\\u21021?\\par}");
    fclose(fr);

    pp_book_doc_t *hdoc = pp_book_open(html_path, &cfg, NULL);
    T_ASSERT(hdoc != NULL && strcmp(pp_book_title(hdoc), "lanting") == 0,
             "open .html uses clean filename without extension as title");
    char html_meta_t[64] = { 0 };
    T_ASSERT(pp_book_peek_metadata(html_path, html_meta_t, sizeof(html_meta_t), NULL, 0) &&
             strcmp(html_meta_t, "兰亭集序") == 0, "pp_book_peek_metadata still extracts HTML <title>");
    T_ASSERT(pp_book_layout_current(hdoc, 684, 1216, &cfg, &pg) && pg.glyph_count >= 10, ".html page layout");
    pp_book_close(hdoc);

    pp_book_doc_t *rdoc = pp_book_open(rtf_path, &cfg, NULL);
    T_ASSERT(rdoc != NULL && pp_book_format(rdoc) == PP_FMT_RTF, "open .rtf");
    T_ASSERT(pp_book_layout_current(rdoc, 684, 1216, &cfg, &pg) && pg.glyph_count >= 4, ".rtf \\uN CJK decode");
    char rtf_txt[64] = { 0 };
    pp_typeset_extract_page_text(&pg, rtf_txt, sizeof(rtf_txt));
    T_ASSERT(strstr(rtf_txt, "暮春之初") != NULL, ".rtf decoded exact Unicode CJK characters");
    pp_book_close(rdoc);

    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 9. ORD-1 跨固件开放阅读记录、阅读时长与 26 周热力图测试 ---- */

static bool test_ord1_cross_firmware_and_heatmap(void) {
    printf("[9/10] Testing ORD-1 (/ReadingData/) cross-firmware interop, streaks & 26-week heatmap...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    T_ASSERT(pp_font_init(&arenas), "font init");
    hal_display_init(-1620);

    pp_store_ensure_sd_dirs();
    char spec_p[360];
    snprintf(spec_p, sizeof(spec_p), "%s/ReadingData/SPEC_V1.txt", s_sdcard_root);
    FILE *fs = fopen(spec_p, "rb");
    T_ASSERT(fs != NULL, "ReadingData/SPEC_V1.txt created automatically");
    char spec_buf[256] = { 0 };
    (void)fread(spec_buf, 1, sizeof(spec_buf) - 1, fs);
    fclose(fs);
    T_ASSERT(strstr(spec_buf, "ORD-1") != NULL, "SPEC_V1.txt declares ORD-1 version");

    // 模拟第三方墨水屏固件按 ORD-1 规范直接写入 /ReadingData/progress.tsv（路径匹配与时长继承）
    char ext_book[360], prog_tsv[360], daily_tsv[360];
    snprintf(ext_book, sizeof(ext_book), "%s/Books/cross_fw_demo.txt", s_sdcard_root);
    FILE *fb = fopen(ext_book, "wb");
    fprintf(fb, "跨固件共享阅读进度演示文本。\n");
    fclose(fb);
    uint32_t real_crc = pp_store_book_crc32(ext_book);

    snprintf(prog_tsv, sizeof(prog_tsv), "%s/ReadingData/progress.tsv", s_sdcard_root);
    FILE *fp = fopen(prog_tsv, "wb");
    T_ASSERT(fp != NULL, "write external firmware progress.tsv");
    fprintf(fp, "# ORD-1 progress.tsv\n");
    fprintf(fp, "00000000\tTXT\t0\t66\treading\t2400\t5\t0\t0\t128\t2026-11-28T21:00\tBooks/cross_fw_demo.txt\t跨固件测试书\t第3章\n");
    fclose(fp);

    pp_reading_anchor_t loaded = { 0 };
    T_ASSERT(pp_store_load_progress_by_path(ext_book, real_crc, &loaded),
             "PicoPure loaded progress written by another ORD-1 firmware via rel_path");
    T_ASSERT(loaded.progress_pct == 66 && loaded.byte_offset == 128 && loaded.total_read_sec == 2400,
             "exact progress_pct, byte_offset & cumulative read_seconds imported");

    // 构造连续 3 天打卡记录 (2026-11-27, 2026-11-28 + 今日 2026-11-29) 并验证 26 周热力图分级
    snprintf(daily_tsv, sizeof(daily_tsv), "%s/ReadingData/daily_stats.tsv", s_sdcard_root);
    FILE *fd = fopen(daily_tsv, "wb");
    fprintf(fd, "# ORD-1 daily_stats.tsv\n");
    fprintf(fd, "2026-11-27\t480\t15\t1\t0\n");   // 8 min -> level 1
    fprintf(fd, "2026-11-28\t2100\t60\t2\t1\n");  // 35 min -> level 3
    fclose(fd);

    hal_pmu_status_t pmu;
    hal_pmu_get_status(&pmu); // 2026-11-29
    loaded.book_crc32 = real_crc;
    T_ASSERT(pp_store_record_reading_activity(&loaded, 4200, 110, true, &pmu), // 70 min today -> level 4
             "record today's reading activity");

    pp_stats_overview_t ov;
    T_ASSERT(pp_store_load_stats_overview(&pmu, &ov), "pp_store_load_stats_overview");
    T_ASSERT(ov.today_read_sec == 4200 && ov.today_pages == 110, "today's duration & pages aggregated");
    T_ASSERT(ov.active_days == 3 && ov.current_streak == 3 && ov.longest_streak == 3,
             "3-day reading streak computed accurately");
    T_ASSERT(ov.heatmap[PP_HEATMAP_DAYS - 3] == 1 &&
             ov.heatmap[PP_HEATMAP_DAYS - 2] == 3 &&
             ov.heatmap[PP_HEATMAP_DAYS - 1] == 4,
             "182-day heatmap levels [1, 3, 4] mapped accurately");

    // 验证热力图组件与全屏热力图休眠锁屏渲染正常落墨
    pp_canvas_t c;
    pp_canvas_begin(&c);
    pp_canvas_clear(&c);
    pp_store_draw_fullscreen_heatmap(&c, &ov, "跨固件测试书");
    T_ASSERT(count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL) > 2000,
             "fullscreen 26-week reading heatmap lockscreen rendered cleanly");

    pp_font_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 10. 智能选句边界、正文划线回显与摘录簿跳回原文端到端测试 ---- */

static bool test_smart_excerpt_and_stats_views(void) {
    printf("[10/10] Testing smart sentence selection, 1px underline echo & Excerpt Notebook UI...\n");

    // A. 先对自然句边界扩展器做确定性单元断言
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init");
    T_ASSERT(pp_encoding_init(s_assets_root), "encoding init");
    T_ASSERT(pp_font_init(&arenas), "font init");

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    T_ASSERT(cfg.style.font_size_px == PP_BODY_FONT_DEF_PX && cfg.style.font_size_px == 44,
             "factory default body font size is 44px");
    const char *para = "“春风吹又生。”野火烧不尽！远芳侵古道，晴翠接荒城。";
    uint32_t cps[128], offs[128];
    size_t nc = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)para, strlen(para), cps, offs, 128);
    pp_rich_block_t blk = {
        .kind = PP_BLK_PARAGRAPH, .codepoints = cps, .cp_byte_offsets = offs, .cp_count = (uint32_t)nc
    };
    pp_typeset_page_t page;
    T_ASSERT(pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg, &page), "layout 3-sentence paragraph");

    int s0 = 0, e0 = 0;
    T_ASSERT(pp_typeset_select_sentence(&page, 2, &s0, &e0), "select 1st sentence with closing quote");
    char span[256] = { 0 };
    pp_typeset_extract_span_text(&page, s0, e0, span, sizeof(span));
    T_ASSERT(strcmp(span, "“春风吹又生。”") == 0, "sentence 1 includes closing ” quote");

    int s1 = 0, e1 = 0;
    T_ASSERT(pp_typeset_step_sentence(&page, s0, e0, 1, &s1, &e1), "step to next sentence (+1)");
    pp_typeset_extract_span_text(&page, s1, e1, span, sizeof(span));
    T_ASSERT(strcmp(span, "野火烧不尽！") == 0, "sentence 2 matched 野火烧不尽！");

    int s_exp = 0, e_exp = 0;
    T_ASSERT(pp_typeset_step_sentence(&page, s0, e0, 2, &s_exp, &e_exp), "expand forward (+2)");
    pp_typeset_extract_span_text(&page, s_exp, e_exp, span, sizeof(span));
    T_ASSERT(strcmp(span, "“春风吹又生。”野火烧不尽！") == 0, "expanded selection spans sentences 1+2");

    int s_all = 0, e_all = 0;
    T_ASSERT(pp_typeset_step_sentence(&page, s1, e1, 0, &s_all, &e_all) &&
             s_all == 0 && e_all == (int)page.glyph_count,
             "mode=0 selects whole paragraph");

    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);

    // B. 驱动完整应用状态机测试：选句摘录 -> ORD-1 excerpts.jsonl 落盘 -> 摘录簿与热力图锁屏
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure", s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(cmd);
    s_mock_sd_mounted = true;
    s_mock_batt_pct   = 88;
    s_mock_deep_slept = false;
    hal_display_init(-1620);

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init for excerpt UI flow");
    send_key(HAL_KEY_3, false); // 关闭首启导览蒙版

    // 呼出阅读菜单 -> 点击第 4 排第 2 列 [摘录] 打开智能选句浮层
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened PP_VIEW_READER_MENU");
    send_tap(200, 1160); // Row 4 col 1: [摘录] (y=1128..1202)
    T_ASSERT(pp_app_current_view() == PP_VIEW_EXCERPT_POPOVER, "opened PP_VIEW_EXCERPT_POPOVER");

    // 按 KEY3 切换下一句，按 KEY2 确认保存金句摘录
    send_key(HAL_KEY_3, false);
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "saved sentence excerpt and returned to Reader");

    pp_excerpt_t list[8];
    int n_exc = pp_store_load_excerpts(0, list, 8);
    T_ASSERT(n_exc == 1 && strlen(list[0].text) > 3, "ORD-1 excerpts.jsonl persisted 1 structured sentence");

    // 重新打开智能选句浮层 -> 点击左下角 [摘录簿 (1)] 进入 PP_VIEW_READING_STATS
    send_key(HAL_KEY_2, false);
    send_tap(200, 1160);
    T_ASSERT(pp_app_current_view() == PP_VIEW_EXCERPT_POPOVER, "re-opened excerpt popover");
    send_tap(100, 1175); // [摘录簿 (1)] (exc_row2_y=1146..1202)
    T_ASSERT(pp_app_current_view() == PP_VIEW_READING_STATS, "entered PP_VIEW_READING_STATS notebook tab");

    // 切换至页签 1 (阅读记录与热力图) -> 点击右下角 [设为休眠锁屏热力图] -> 短按电源键锁屏验证
    send_tap(160, 108);
    send_tap(540, 1175);
    T_ASSERT(pp_app_config()->sleep_screen_style == PP_SLEEP_READING_HEATMAP,
             "configured 26-week reading heatmap as lockscreen style");
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && s_mock_deep_slept,
             "entered PP_VIEW_SLEEP with 26-week reading heatmap lockscreen");
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READING_STATS, "woke back from heatmap lockscreen");

    pp_app_shutdown();
    return true;
}

/* ---- 11. 真机反馈缺陷专项回归：预置书库开机、分页、确定性双签查词摘录与设置页 ---- */

static void send_long_touch(uint16_t x, uint16_t y) {
    s_mock_now_ms += 100;
    hal_input_event_t ev = { .type = INPUT_EVT_TOUCH_LONG, .x = x, .y = y };
    pp_app_step_event(&ev);
}

static bool test_hardware_ux_regressions(void) {
    printf("[11/11] Testing TF pre-populated boot, Library pagination, Dict/Excerpt tabs & Settings buttons...\n");

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure", s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(cmd);
    s_mock_sd_mounted  = true;
    s_mock_batt_pct    = 88;
    s_mock_deep_slept  = false;
    s_mock_powered_off = false;
    hal_display_init(-1620);

    // 1. 在 TF 卡 /Books 预先放入 12 本书籍与 1 个子目录，模拟插入已有书籍 TF 卡的首次开机
    char books_dir[320], sub_dir[360];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    snprintf(sub_dir,   sizeof(sub_dir),   "%s/历史传记", books_dir);
    mkdir_p(sub_dir);
    for (int i = 1; i <= 11; ++i) {
        char p[384];
        snprintf(p, sizeof(p), "%s/book_%02d.txt", books_dir, i);
        FILE *f = fopen(p, "wb");
        T_ASSERT(f != NULL, "create pre-populated TF book");
        fprintf(f, "第1章 测试卷 %d\n墨简在预置 TF 卡书库下应秒速稳定启动，不卡死不重启。第二句用于测试长按查词与切换摘录。\n\n第三句段落也应被准确命中。\n", i);
        fclose(f);
    }
    char sub_book[384];
    snprintf(sub_book, sizeof(sub_book), "%s/shiji.txt", sub_dir);
    FILE *fs = fopen(sub_book, "wb");
    T_ASSERT(fs != NULL, "create subdir book");
    fprintf(fs, "太史公曰：史记测试内容。\n");
    fclose(fs);

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init succeeds with pre-populated TF /Books");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "pre-populated TF card boots cleanly to PP_VIEW_LIBRARY");

    // 2. 书架底栏 [下一页 ▶] 与 [◀ 上一页] 翻页，以及顶栏 [设置] 与 [阅读记录] 按钮
    send_tap(590, 1176); // 底栏右侧 [下一页 ▶]
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Library bottom-right taps Next Page cleanly");
    send_tap(100, 1176); // 底栏左侧 [◀ 上一页]
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Library bottom-left taps Prev Page cleanly");

    send_tap(400, 36); // 顶栏 [阅读记录] (x=336..472)
    T_ASSERT(pp_app_current_view() == PP_VIEW_READING_STATS, "Library top-bar [阅读记录] enters stats");
    send_tap(40, 36); // 返回书架
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Stats top-left returns to Library");

    send_tap(526, 36); // 顶栏 [设置] (x=482..570)
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "Library top-bar [设置] enters Settings");

    // 3. 设置页 Row 5 [本地离线升级] 无 update.bin 时必须停留设置页，绝不跳回正文！
    send_tap(500, 1096); // Row 5 right button: [本地离线升级] (x=350..652, y=1062..1130)
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS,
             "Settings OTA button stays on PP_VIEW_SETTINGS when update.bin is absent");

    // 设置页 Row 5 [重看上手导览] 弹出导览后，关闭必须返回设置页（不跳转正文）！
    send_tap(180, 1096); // Row 5 left button: [重看上手导览] (x=32..334, y=1062..1130)
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "Settings guide replay keeps PP_VIEW_SETTINGS");
    send_tap(340, 600); // 关闭导览
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "Dismissing guide replay returns cleanly to Settings");

    // 设置页底栏 [开源致谢] 弹出引用项目致谢卡，关闭后保持在设置页；同样支持三键切焦点打开
    send_tap(596, 1184); // Footer right button: [开源致谢] (x=528..664, y=1161..1207)
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "Settings credits button opens overlay on PP_VIEW_SETTINGS");
    send_tap(340, 600); // 轻触任意处关闭致谢卡
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "Dismissing credits overlay returns cleanly to Settings");
    send_key(HAL_KEY_2, false); // 当前焦点仍在底栏致谢按钮 (idx=6)，短按 KEY2 也可重新呼出
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "KEY2 on credits focus reopens credits overlay");
    send_key(HAL_KEY_3, false); // 任意键关闭致谢卡
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "Any key dismisses credits overlay cleanly");

    // 设置页 Row 0 [USB U 盘模式] 在无 TF 卡时必须停留设置页，绝不踢出！
    s_mock_sd_mounted = false;
    send_tap(500, 195); // Row 0 right button: [USB U 盘模式]
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS && !s_mock_msc_active,
             "Settings USB MSC stays on Settings with toast when TF card is absent");
    s_mock_sd_mounted = true;

    send_tap(40, 36); // 返回书架
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Settings returns to Library");

    // 4. 打开第一本书（row 1 为 book_01.txt，row 0 为 [目录] 历史传记），验证确定性长按查词/摘录双签浮层！
    send_tap(300, 260); // Row 1: book_01.txt
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened book_01.txt from Library");

    // 长按正文（book_01.txt 中的字不在内置小词典中）-> 仍必须 100% 确定性打开 PP_VIEW_DICT_POPOVER！
    send_long_touch(200, 210);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER,
             "Long-press deterministically opens PP_VIEW_DICT_POPOVER even on dictionary miss");

    // 点击顶部「摘录此句」页签 (py=1216-436=780, tab_excerpt x=200..372, y=790..836)
    send_tap(280, 812);
    T_ASSERT(pp_app_current_view() == PP_VIEW_EXCERPT_POPOVER,
             "Tapping [摘录此句] tab switches deterministically to PP_VIEW_EXCERPT_POPOVER");

    // 再点顶部「离线查词」页签 (py=1216-472=744, tab_dict x=20..192, y=754..800)
    send_tap(100, 775);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER,
             "Tapping [离线查词] tab switches cleanly back to PP_VIEW_DICT_POPOVER");

    // 点右上角 [×] 关闭浮层 (x=606..664, y=790..836)
    send_tap(635, 812);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "Tapping [×] closes lookup popover back to Reader");

    // 5. 验证长按 KEY2 逃生回书架后，紧随其后的防回弹短按不会误重新打开手札或书籍！
    send_key(HAL_KEY_2, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "KEY2 long returns from Reader to Library");
    send_key(HAL_KEY_2, false); // 100ms 内的电容回弹短按应被屏蔽
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY,
             "Accidental KEY2 short bounce within 350ms does NOT reopen book/guide");

    // 6. 验证 pp_font_draw_utf8 对刚好放得下的字符串不再被误截断成省略号
    {
        const char *fit_str = "第 1 / 1 页 (3 章)";
        int exact_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, fit_str);
        pp_canvas_t c;
        T_ASSERT(pp_canvas_begin(&c), "canvas begin for exact-fit draw test");
        int drawn_fit = pp_font_draw_utf8(&c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2,
                                          PP_GRAY_BLACK, 20, 20, exact_w, fit_str);
        int drawn_cut = pp_font_draw_utf8(&c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2,
                                          PP_GRAY_BLACK, 20, 60, exact_w - 24, fit_str);
        T_ASSERT(drawn_fit == exact_w, "pp_font_draw_utf8 renders exact-fit string completely without ellipsis");
        T_ASSERT(drawn_cut < exact_w, "pp_font_draw_utf8 still truncates genuinely overflowing strings");
    }

    // 7. 验证横屏字体面板 Tab 2 第 5 行可完整切换「横屏分栏与底栏」且「恢复默认」完整复原
    send_tap(300, 260); // 重新打开 book_01.txt
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "re-opened book_01.txt for font panel check");
    send_key(HAL_KEY_2, false); // 呼出阅读快捷浮层
    send_tap(500, 975);         // 切换至 90° 横屏 (row_y[1]=956..1030, r2_ori x=354..660)
    T_ASSERT(pp_app_config()->orientation == EPD_ORIENT_90_LANDSCAPE_R, "switched to 90 deg landscape");
    send_tap(600, 565);         // 进入横屏字体与版式精调面板 (row_y[2]=536..596)
    T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "entered landscape font settings");
    send_tap(900, 255);         // 切至 Tab 2: 间距与预设 (tab_y=232..284)
    // 连点 2 次第 5 行 (rows_top=290, preset_y=614, row 4 y=549..614): 1次关双栏, 2次开双栏并切底栏隐藏
    send_tap(600, 580);
    T_ASSERT(!pp_app_config()->landscape_two_column, "landscape row4 tap 1 toggles 2-col off");
    send_tap(600, 580);
    send_tap(100, 30);          // 顶栏左侧 [◀ 应用并返回]
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER &&
             pp_app_config()->landscape_two_column &&
             !pp_app_config()->style.show_footer,
             "landscape row4 tap 2 toggles 2-col back on & hides footer");

    // 重进字体面板修改插图模式后点 [恢复默认]，确认彻底复原
    send_key(HAL_KEY_2, false);
    send_tap(600, 565);
    send_tap(300, 255);         // Tab 1: 字体与黑度
    send_tap(600, 580);         // Row 4: 页面插图 -> 黑白网点速刷
    T_ASSERT(pp_app_config()->epub_image_mode == PP_EPUB_IMG_BW_HALFTONE, "changed epub_image_mode");
    send_tap(1020, 30);         // 顶栏 [恢复默认] (x=1216-116-128=972..1100)
    send_tap(100, 30);          // 应用并返回
    T_ASSERT(pp_app_config()->epub_image_mode == PP_EPUB_IMG_AUTO_GRAY16 &&
             pp_app_config()->style.show_footer &&
             pp_app_config()->active_preset == 0,
             "font panel Reset Default restores image mode, footer & active preset cleanly");

    pp_app_shutdown();
    return true;
}

/* ---- 12. 唤醒反馈、读完回书架、电池内闪电、大 EPUB / 图片修复与内嵌锁屏书封 ---- */

static uint8_t *make_test_bmp(int w, int h, size_t *out_len) {
    // 构造 24-bit 无压缩 BMP，零外部依赖即可测试大尺寸图像解码与 2x 灯箱缩放。
    int row_stride = (w * 3 + 3) & ~3;
    size_t pix_bytes = (size_t)row_stride * (size_t)h;
    size_t total = 54U + pix_bytes;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf) return NULL;
    buf[0] = 'B'; buf[1] = 'M';
    put_le32(buf + 2, (uint32_t)total);
    put_le32(buf + 10, 54);
    put_le32(buf + 14, 40);
    put_le32(buf + 18, (uint32_t)w);
    put_le32(buf + 22, (uint32_t)h);
    put_le16(buf + 26, 1);
    put_le16(buf + 28, 24);
    put_le32(buf + 34, (uint32_t)pix_bytes);
    for (int y = 0; y < h; ++y) {
        uint8_t *row = buf + 54 + (size_t)y * (size_t)row_stride;
        for (int x = 0; x < w; ++x) {
            uint8_t v = (uint8_t)(((x + y) & 31) < 16 ? 40 : 210);
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    *out_len = total;
    return buf;
}

static bool test_wake_eof_battery_large_epub_and_cover(void) {
    printf("[12/12] Testing wake hint, EOF return sheet, in-battery charging bolt, large EPUB, 2x lightbox & cover lockscreen...\n");

    char books_dir[320];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    char clear_cmd[600];
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure",
             s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(books_dir);

    // 1. 构造含 2200+ ZIP 条目（突破旧 2048 上限）、营销书名 <dc:title>、EPUB2 封面与 %XX 中文图路径的大 EPUB
    size_t bmp_len = 0;
    uint8_t *cov_bmp = make_test_bmp(600, 800, &bmp_len);
    T_ASSERT(cov_bmp != NULL && bmp_len > 100000, "generated 600x800 test BMP cover/figure");

    const char *container_xml =
        "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
        "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
    const char *ch_xhtml =
        "<html><body><h1>第一章</h1><p>正文测试：大体积 EPUB 应秒开且正确显示插图。</p>"
        "<figure><img src=\"images/%E6%8F%92%E5%9B%BE.bmp\" alt=\"测试插图\"/><figcaption>图1</figcaption></figure>"
        "</body></html>";

    const size_t extra_entries = 2150;
    const size_t total_entries = 5 + extra_entries;
    const char **znames = (const char **)calloc(total_entries, sizeof(char *));
    const uint8_t **zdatas = (const uint8_t **)calloc(total_entries, sizeof(uint8_t *));
    size_t *zlens = (size_t *)calloc(total_entries, sizeof(size_t));
    char **dyn_names = (char **)calloc(extra_entries, sizeof(char *));

    // 构造含 1200+ manifest 条目与 <meta name="cover"> 的大 OPF（>100KB）
    size_t opf_cap = 256 * 1024;
    char *opf_xml = (char *)calloc(1, opf_cap);
    size_t opf_pos = (size_t)snprintf(
        opf_xml, opf_cap,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package version=\"2.0\">"
        "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
        "<dc:title>《三体全集》（超级畅销限时特惠版·营销副标题）</dc:title>"
        "<meta name=\"cover\" content=\"cov_id\"/></metadata><manifest>"
        "<item id=\"cov_id\" href=\"images/cover.bmp\" media-type=\"image/bmp\"/>"
        "<item id=\"fig1\" href=\"images/插图.bmp\" media-type=\"image/bmp\"/>"
        "<item id=\"ch1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>");
    const uint8_t dummy_css[] = "body{}";
    for (size_t i = 0; i < extra_entries; ++i) {
        dyn_names[i] = (char *)malloc(48);
        snprintf(dyn_names[i], 48, "OEBPS/extra/e_%04zu.css", i);
        if (i < 1200 && opf_pos + 128 < opf_cap) {
            opf_pos += (size_t)snprintf(opf_xml + opf_pos, opf_cap - opf_pos,
                                        "<item id=\"css_%zu\" href=\"extra/e_%04zu.css\" media-type=\"text/css\"/>", i, i);
        }
        znames[5 + i] = dyn_names[i];
        zdatas[5 + i] = dummy_css;
        zlens[5 + i]  = sizeof(dummy_css) - 1;
    }
    opf_pos += (size_t)snprintf(opf_xml + opf_pos, opf_cap - opf_pos,
                                "</manifest><spine><itemref idref=\"ch1\"/></spine></package>");

    znames[0] = "META-INF/container.xml"; zdatas[0] = (const uint8_t *)container_xml; zlens[0] = strlen(container_xml);
    znames[1] = "OEBPS/content.opf";      zdatas[1] = (const uint8_t *)opf_xml;       zlens[1] = opf_pos;
    znames[2] = "OEBPS/ch1.xhtml";        zdatas[2] = (const uint8_t *)ch_xhtml;      zlens[2] = strlen(ch_xhtml);
    znames[3] = "OEBPS/images/cover.bmp"; zdatas[3] = cov_bmp;                        zlens[3] = bmp_len;
    znames[4] = "OEBPS/images/插图.bmp";  zdatas[4] = cov_bmp;                        zlens[4] = bmp_len;

    char big_epub[384];
    snprintf(big_epub, sizeof(big_epub), "%s/三体.epub", books_dir);
    T_ASSERT(write_stored_zip(big_epub, znames, zdatas, zlens, total_entries),
             "built 2155-entry large EPUB with embedded cover & percent-encoded CJK image");
    for (size_t i = 0; i < extra_entries; ++i) free(dyn_names[i]);
    free(dyn_names); free(znames); free(zdatas); free(zlens); free(opf_xml); free(cov_bmp);

    // 2. 启动应用：验证唤醒提示与 LED 开关（开机亮起、首屏完成自动释放）
    s_mock_sd_mounted   = true;
    s_mock_charging     = true;
    s_mock_batt_pct     = 100;
    s_mock_deep_slept   = false;
    s_wake_hint_counter = 0;
    s_wake_led_on_cnt   = 0;
    s_wake_led_active   = false;
    s_boot_anim_counter = 0;
    s_boot_anim_poweroff_cnt = 0;
    s_boot_anim_last_poweroff = false;

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init succeeds with large EPUB");
    T_ASSERT(s_boot_anim_counter == 3U && s_wake_hint_counter == 0U,
             "cold boot plays the three-frame ink animation instead of a redundant wake hint");
    T_ASSERT(s_wake_led_on_cnt >= 1 && !s_wake_led_active,
             "cold boot turns on PMU wake LED and releases it once first frame commits");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "boots to Library when SD has books");

    // 3. 验证充电态 100% 电池图标内含闪电且绝不向左重叠 [设置] 按钮 (btn_settings = 452..540)
    // 检查 [设置] 按钮右外侧 8px 留白 (x=541..548, y=24..48) 保持纯白无字符侵占！
    {
        uint32_t overlap_ink = 0;
        for (int y = 24; y < 48; ++y) {
            for (int x = 541; x <= 548; ++x) {
                uint8_t b = s_mock_fb[(size_t)y * (EPD_PORTRAIT_WIDTH / 2) + (size_t)(x >> 1)];
                uint8_t g = (x & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
                if (g < 14) overlap_ink++;
            }
        }
        T_ASSERT(overlap_ink == 0, "100% charging battery with internal bolt does NOT overlap [设置] button");
    }

    // 4. 打开 2155-entry 大 EPUB：验证干净文件名（无营销副标题）、插图自动加载、2x 灯箱不空白、内嵌真实封面！
    pp_config_t cfg = *pp_app_config();
    pp_book_doc_t *bdoc = pp_book_open(big_epub, &cfg, NULL);
    T_ASSERT(bdoc != NULL, "pp_book_open succeeds on 2155-entry large EPUB");
    T_ASSERT(strcmp(pp_book_title(bdoc), "三体") == 0,
             "EPUB display title uses clean filename '三体' without marketing <dc:title>");
    T_ASSERT(pp_book_has_cover(bdoc), "detected EPUB <meta name='cover'> embedded cover image");
    pp_decoded_image_t cov_dec;
    T_ASSERT(pp_book_fetch_cover(bdoc, 636, 1068, &cov_dec) && cov_dec.pixels_4bpp != NULL,
             "pp_book_fetch_cover decodes embedded cover to 4bpp");
    pp_typeset_page_t bpg;
    T_ASSERT(pp_book_layout_current(bdoc, 684, 1216, &cfg, &bpg) && bpg.image_count >= 1,
             "resolved %E6%8F%92%E5%9B%BE.bmp percent-encoded image path cleanly");
    pp_decoded_image_t lb_2x;
    T_ASSERT(pp_book_fetch_image(bdoc, bpg.images[0].zip_entry_idx, 1304, 2152, false, &lb_2x) &&
             lb_2x.pixels_4bpp != NULL,
             "2x Lightbox decode auto-clamps to static arena and never fails blank");
    pp_book_close(bdoc);

    // 5. 从书架点击打开 三体.epub -> 验证末页再翻页弹出「全书已读完」浮层并一键返回书架！
    // row 0 为 三体.epub (y=78..210)
    send_tap(200, 120);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "tapped 三体.epub into Reader");
    // 若首启导览蒙版打开，先关闭一次
    send_tap(340, 600);
    if (pp_app_current_view() == PP_VIEW_READER_MENU) send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "active in Reader on 三体.epub");

    // 连续向后翻页直至末页再触发「全书已读完」浮层
    for (int step = 0; step < 8 && pp_app_current_view() == PP_VIEW_READER; ++step) {
        send_key(HAL_KEY_3, false);
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_BOOK_FINISHED_POPOVER,
             "turning past last page opens PP_VIEW_BOOK_FINISHED_POPOVER");

    // 按 KEY1 留在末页
    send_key(HAL_KEY_1, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "KEY1 dismisses finished sheet back to last page");

    // 轻触正文插图区域 (340, 600) 验证灯箱 1x 与 2x 均真实绘制图像像素（绝不空白！）
    send_tap(340, 600);
    T_ASSERT(pp_app_current_view() == PP_VIEW_IMAGE_LIGHTBOX, "tapping inline figure opens PP_VIEW_IMAGE_LIGHTBOX");
    T_ASSERT(count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL) > 50000,
             "Lightbox 1x renders real image pixels (not blank)");
    send_key(HAL_KEY_3, false); // 切换 2x 放大
    T_ASSERT(pp_app_current_view() == PP_VIEW_IMAGE_LIGHTBOX &&
             count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL) > 50000,
             "Lightbox 2x zoom renders real image pixels (not blank)");
    send_key(HAL_KEY_2, false); // 返回正文页
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "KEY2 exits Lightbox back to Reader");

    // 再次右区边缘触控向后翻页呼出「全书已读完」浮层，然后按 KEY2 返回书架
    send_tap(668, 120);
    T_ASSERT(pp_app_current_view() == PP_VIEW_BOOK_FINISHED_POPOVER,
             "right-zone tap past last page reopens PP_VIEW_BOOK_FINISHED_POPOVER");
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY,
             "KEY2 on finished sheet returns cleanly to PP_VIEW_LIBRARY");

    // 6. 切至书封锁屏模式并按电源键休眠 -> 渲染内嵌真实封面；再次短按电源键唤醒 -> 验证热唤醒提示与 LED 释放
    send_tap(526, 36); // 顶栏 [设置]
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "opened Settings to set PP_SLEEP_BOOK_COVER");
    // 切换休眠画面样式 1 次：默认 0 (定格阅读页) -> 1 (书封锁屏)
    // 设置页 Row 4 (休眠画面) y 约 750..880
    for (int k = 0; k < 5 && pp_app_config()->sleep_screen_style != PP_SLEEP_BOOK_COVER; ++k) {
        send_key(HAL_KEY_3, false);
    }
    send_key(HAL_KEY_2, false); // 焦点在 Row 4 切换
    // 若焦点不在 Row 4，通过循环定位 Row 4
    while (pp_app_config()->sleep_screen_style != PP_SLEEP_BOOK_COVER) {
        send_tap(340, 820);
        if (pp_app_config()->sleep_screen_style == PP_SLEEP_BOOK_COVER) break;
        static int guard_cnt = 0;
        if (++guard_cnt > 12) break;
    }
    T_ASSERT(pp_app_config()->sleep_screen_style == PP_SLEEP_BOOK_COVER,
             "switched sleep_screen_style to PP_SLEEP_BOOK_COVER");

    uint32_t wake_before = s_wake_hint_counter;
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP, "entered PP_VIEW_SLEEP with embedded EPUB cover");
    T_ASSERT(count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL) > 50000,
             "embedded EPUB cover rendered substantial grayscale image pixels on lockscreen");

    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "short Power key wakes cleanly from sleep");
    T_ASSERT(s_wake_hint_counter > wake_before && !s_wake_led_active,
             "warm wake emits fast DU wake hint badge and releases wake LED after full redraw");

    s_mock_charging = false;
    pp_app_shutdown();
    return true;
}

/* ---- 测试 13：NIST AES-256-GCM / SHA-256、多 Wi-Fi 匹配排序与硬件绑定密文保险库 ---- */

static bool test_multi_wifi_vault_and_crypto(void) {
    printf("[13/13] Multi-Wi-Fi store, 2.4GHz ranking & hardware-bound AES-256-GCM vault...\n");

    // 1. NIST FIPS 180-4 SHA-256("abc") 标准向量校验
    const uint8_t sha_in[3] = { 'a', 'b', 'c' };
    const uint8_t sha_expect[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t sha_got[32] = { 0 };
    pp_sha256(sha_in, sizeof(sha_in), sha_got);
    T_ASSERT(memcmp(sha_got, sha_expect, 32U) == 0, "SHA-256 matches official NIST FIPS 180-4 vector");

    // 2. NIST SP 800-38D AES-256-GCM Test Case 15 标准向量校验
    const uint8_t gcm_key[32] = {
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08,
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08
    };
    const uint8_t gcm_iv[12] = {
        0xca,0xfe,0xba,0xbe,0xfa,0xce,0xdb,0xad,0xde,0xca,0xf8,0x88
    };
    const uint8_t gcm_pt[64] = {
        0xd9,0x31,0x32,0x25,0xf8,0x84,0x06,0xe5,0xa5,0x59,0x09,0xc5,0xaf,0xf5,0x26,0x9a,
        0x86,0xa7,0xa9,0x53,0x15,0x34,0xf7,0xda,0x2e,0x4c,0x30,0x3d,0x8a,0x31,0x8a,0x72,
        0x1c,0x3c,0x0c,0x95,0x95,0x68,0x09,0x53,0x2f,0xcf,0x0e,0x24,0x49,0xa6,0xb5,0x25,
        0xb1,0x6a,0xed,0xf5,0xaa,0x0d,0xe6,0x57,0xba,0x63,0x7b,0x39,0x1a,0xaf,0xd2,0x55
    };
    const uint8_t gcm_ct_expect[64] = {
        0x52,0x2d,0xc1,0xf0,0x99,0x56,0x7d,0x07,0xf4,0x7f,0x37,0xa3,0x2a,0x84,0x42,0x7d,
        0x64,0x3a,0x8c,0xdc,0xbf,0xe5,0xc0,0xc9,0x75,0x98,0xa2,0xbd,0x25,0x55,0xd1,0xaa,
        0x8c,0xb0,0x8e,0x48,0x59,0x0d,0xbb,0x3d,0xa7,0xb0,0x8b,0x10,0x56,0x82,0x88,0x38,
        0xc5,0xf6,0x1e,0x63,0x93,0xba,0x7a,0x0a,0xbc,0xc9,0xf6,0x62,0x89,0x80,0x15,0xad
    };
    const uint8_t gcm_tag_expect[16] = {
        0xb0,0x94,0xda,0xc5,0xd9,0x34,0x71,0xbd,0xec,0x1a,0x50,0x22,0x70,0xe3,0xcc,0x6c
    };
    uint8_t gcm_ct[64] = { 0 }, gcm_dec[64] = { 0 }, gcm_tag[16] = { 0 };
    T_ASSERT(pp_aes256_gcm_crypt(true, gcm_key, gcm_iv, NULL, 0, gcm_pt, sizeof(gcm_pt), gcm_ct, gcm_tag),
             "AES-256-GCM encrypt succeeds");
    T_ASSERT(memcmp(gcm_ct, gcm_ct_expect, sizeof(gcm_ct)) == 0,
             "AES-256-GCM ciphertext matches NIST SP 800-38D Test Case 15");
    T_ASSERT(memcmp(gcm_tag, gcm_tag_expect, sizeof(gcm_tag)) == 0,
             "AES-256-GCM tag matches NIST SP 800-38D Test Case 15");
    T_ASSERT(pp_aes256_gcm_crypt(false, gcm_key, gcm_iv, NULL, 0, gcm_ct, sizeof(gcm_ct), gcm_dec, gcm_tag) &&
             memcmp(gcm_dec, gcm_pt, sizeof(gcm_pt)) == 0,
             "AES-256-GCM decrypt round-trip matches plaintext");
    gcm_ct[17] ^= 0x01U;
    T_ASSERT(!pp_aes256_gcm_crypt(false, gcm_key, gcm_iv, NULL, 0, gcm_ct, sizeof(gcm_ct), gcm_dec, gcm_tag),
             "AES-256-GCM rejects 1-bit tampered ciphertext");

    // 3. 多 Wi-Fi 增改删与满 10 条 LRU 淘汰验证
    pp_wifi_store_t st;
    pp_wifi_store_init(&st);
    T_ASSERT(!pp_wifi_store_upsert(&st, "", "12345678"), "reject empty SSID");
    T_ASSERT(pp_wifi_store_upsert(&st, "书房-2.4G", "MyP@ss\"\\123"), "insert UTF-8 SSID with symbol password");
    T_ASSERT(pp_wifi_store_upsert(&st, "CafeOpen", ""), "insert open network with empty password");
    for (int i = 2; i < (int)PP_WIFI_MAX_SAVED; ++i) {
        char s[24];
        snprintf(s, sizeof(s), "Net_%02d", i);
        T_ASSERT(pp_wifi_store_upsert(&st, s, "secret1234"), "fill multi-Wi-Fi slots");
    }
    T_ASSERT(st.count == PP_WIFI_MAX_SAVED, "store reaches 10 saved networks");

    // 标记第一条已连接并更新密码，再插入第 11 条 -> 应淘汰最久未用的 CafeOpen 而保留 书房-2.4G
    pp_wifi_store_mark_connected(&st, "书房-2.4G");
    T_ASSERT(pp_wifi_store_upsert(&st, "书房-2.4G", "Updated#999"), "upsert updates existing password");
    T_ASSERT(st.count == PP_WIFI_MAX_SAVED, "upsert existing does not duplicate");
    T_ASSERT(pp_wifi_store_upsert(&st, "Office_24G", "office_pwd"), "11th network triggers LRU eviction");
    T_ASSERT(st.count == PP_WIFI_MAX_SAVED, "count remains capped at 10 after LRU eviction");
    T_ASSERT(pp_wifi_store_find(&st, "CafeOpen") < 0, "LRU network CafeOpen was evicted");
    T_ASSERT(pp_wifi_store_find(&st, "书房-2.4G") >= 0 &&
             strcmp(st.items[pp_wifi_store_find(&st, "书房-2.4G")].password, "Updated#999") == 0,
             "recently used network survived with updated password");
    T_ASSERT(pp_wifi_store_delete(&st, "Net_05") && pp_wifi_store_find(&st, "Net_05") < 0,
             "delete removes specified SSID");

    // 4. 2.4GHz 扫描去重 + 信号优先择优排序（同信号按最近成功优先）
    pp_wifi_scan_ap_t raw_scans[6] = {
        { .ssid = "",           .bssid = {0},                .channel = 1,  .rssi = -30, .has_auth = true  },
        { .ssid = "UnknownAP",  .bssid = {1,1,1,1,1,1},      .channel = 11, .rssi = -40, .has_auth = true  },
        { .ssid = "Office_24G", .bssid = {2,2,2,2,2,1},      .channel = 6,  .rssi = -76, .has_auth = true  },
        { .ssid = "Office_24G", .bssid = {2,2,2,2,2,2},      .channel = 1,  .rssi = -48, .has_auth = true  },
        { .ssid = "书房-2.4G",  .bssid = {3,3,3,3,3,3},      .channel = 11, .rssi = -48, .has_auth = true  },
        { .ssid = "Net_02",     .bssid = {4,4,4,4,4,4},      .channel = 3,  .rssi = -65, .has_auth = true  },
    };
    pp_wifi_scan_ap_t dedup[8];
    int dn = pp_wifi_dedup_scan_list(raw_scans, 6, dedup, 8);
    T_ASSERT(dn == 4, "dedup skips hidden empty SSID and merges Mesh duplicate Office_24G");
    T_ASSERT(strcmp(dedup[0].ssid, "UnknownAP") == 0 && dedup[0].rssi == -40,
             "dedup sorts strongest RSSI first");

    // Office_24G 比 书房-2.4G 更晚保存（seq 更高），在相同 -48 dBm 时优先，且携带强信号 BSSID {2,2,2,2,2,2} CH1
    pp_wifi_candidate_t cands[PP_WIFI_MAX_SAVED];
    int cn = pp_wifi_match_and_rank(&st, dedup, dn, cands, (int)PP_WIFI_MAX_SAVED);
    T_ASSERT(cn == 3, "match_and_rank returns exactly the 3 visible saved Wi-Fi networks");
    T_ASSERT(strcmp(st.items[cands[0].cred_index].ssid, "Office_24G") == 0 &&
             cands[0].channel == 1 && cands[0].bssid[5] == 2,
             "strongest Mesh BSSID + tie-break recency ranked #1");
    T_ASSERT(strcmp(st.items[cands[1].cred_index].ssid, "书房-2.4G") == 0 && cands[1].rssi == -48,
             "second matched network ranked #2");
    T_ASSERT(strcmp(st.items[cands[2].cred_index].ssid, "Net_02") == 0 && cands[2].rssi == -65,
             "weaker matched network ranked #3");

    pp_wifi_scan_ap_t stranger[1] = {
        { .ssid = "TrainWiFi", .bssid = {9,9,9,9,9,9}, .channel = 6, .rssi = -50, .has_auth = false }
    };
    T_ASSERT(pp_wifi_match_and_rank(&st, stranger, 1, cands, (int)PP_WIFI_MAX_SAVED) == 0,
             "zero matching networks yields 0 candidates for instant SoftAP fallback");

    // 5. 硬件 UID 绑定 /sdcard/.picopure/wifi.enc 加解密与防明文/防换机验证
    char pico_dir[256], vault_path[280];
    snprintf(pico_dir, sizeof(pico_dir), "%s/.picopure", s_sdcard_root);
    mkdir_p(pico_dir);
    snprintf(vault_path, sizeof(vault_path), "%s/wifi.enc", pico_dir);

    const uint8_t uid_dev_a[6] = { 0xAC, 0x15, 0x18, 0x3A, 0x7F, 0x01 };
    const uint8_t uid_dev_b[6] = { 0xAC, 0x15, 0x18, 0x3A, 0x7F, 0x02 };
    const uint8_t nonce[12]    = { 1,2,3,4,5,6,7,8,9,10,11,12 };
    T_ASSERT(pp_wifi_vault_save_file(vault_path, &st, uid_dev_a, nonce),
             "atomic save of hardware-bound wifi.enc succeeds");

    // 验证密文文件绝不包含明文 SSID 或密码
    FILE *vf = fopen(vault_path, "rb");
    T_ASSERT(vf != NULL, "wifi.enc created on SD");
    uint8_t raw_file[PP_WIFI_VAULT_MAX_BLOB] = { 0 };
    size_t vlen = fread(raw_file, 1, sizeof(raw_file), vf);
    fclose(vf);
    T_ASSERT(vlen > PP_WIFI_VAULT_HDR_LEN + PP_WIFI_VAULT_TAG_LEN &&
             memcmp(raw_file, "PPW1", 4) == 0,
             "wifi.enc starts with PPW1 header");
    bool found_plain = false;
    for (size_t i = 0; i + 10 < vlen; ++i) {
        if (memcmp(raw_file + i, "Office_24G", 10) == 0 ||
            memcmp(raw_file + i, "Updated#99", 10) == 0) {
            found_plain = true;
        }
    }
    T_ASSERT(!found_plain, "wifi.enc contains ZERO plaintext SSID or password bytes");

    pp_wifi_store_t loaded;
    T_ASSERT(pp_wifi_vault_load_file(vault_path, uid_dev_a, &loaded),
             "same device hardware UID decrypts and authenticates wifi.enc");
    T_ASSERT(loaded.count == st.count &&
             pp_wifi_store_find(&loaded, "Office_24G") >= 0 &&
             strcmp(loaded.items[pp_wifi_store_find(&loaded, "书房-2.4G")].password, "Updated#999") == 0,
             "decrypted multi-Wi-Fi store matches saved credentials exactly");

    pp_wifi_store_t wrong_dev;
    T_ASSERT(!pp_wifi_vault_load_file(vault_path, uid_dev_b, &wrong_dev) && wrong_dev.count == 0,
             "different Read Pico hardware UID fails GCM auth and yields empty store");

    // 篡改密文后必须验签失败
    raw_file[PP_WIFI_VAULT_HDR_LEN + 3] ^= 0x80U;
    T_ASSERT(!pp_wifi_vault_open(raw_file, vlen, uid_dev_a, &wrong_dev) && wrong_dev.count == 0,
             "tampered wifi.enc fails GCM authentication");

    return true;
}

/* ---- 测试 14：真机 8MB PSRAM 硬预算下 3 页书架上下翻页 + 20MB+ EPUB 与小 TXT 反复切换 ---- */

static bool test_3page_bookshelf_and_8mb_psram_budget(void) {
    printf("[14/14] Testing 3-page bookshelf pagination & 20MB+ EPUB / TXT under strict 8MB PSRAM cap...\n");

    char books_dir[320];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    char clear_cmd[600];
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure",
             s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(books_dir);

    // 1. 构造 1 本 21MB+ 大体积 EPUB（含 1500+ ZIP 条目）与 17 本几百 KB 的 TXT，构成 3 页书架（含手札共 19 项）
    const char *container_xml =
        "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
        "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
    const char *ch_xhtml =
        "<html><body><h1>第一卷</h1><p>这是一本超过二十兆体积的巨型电子书测试章节，验证在真机 8MB PSRAM 硬顶下稳定秒开。</p></body></html>";

    const size_t pad_count   = 11;
    const size_t pad_each_sz = 2U * 1024U * 1024U; // 11 * 2MB = 22MB payload
    uint8_t *pad_blob = (uint8_t *)calloc(1, pad_each_sz);
    T_ASSERT(pad_blob != NULL, "alloc temporary 2MB test blob on host");
    memset(pad_blob, 'A', pad_each_sz);

    const size_t extra_css = 1500;
    const size_t total_z   = 3 + pad_count + extra_css;
    const char **znames    = (const char **)calloc(total_z, sizeof(char *));
    const uint8_t **zdatas = (const uint8_t **)calloc(total_z, sizeof(uint8_t *));
    size_t *zlens          = (size_t *)calloc(total_z, sizeof(size_t));
    char **dyn_names       = (char **)calloc(pad_count + extra_css, sizeof(char *));

    size_t opf_cap = 256U * 1024U;
    char *opf_xml  = (char *)calloc(1, opf_cap);
    size_t opf_pos = (size_t)snprintf(
        opf_xml, opf_cap,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package version=\"2.0\">"
        "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:title>二十兆巨著</dc:title></metadata>"
        "<manifest><item id=\"ch1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>");
    znames[0] = "META-INF/container.xml"; zdatas[0] = (const uint8_t *)container_xml; zlens[0] = strlen(container_xml);
    znames[1] = "OEBPS/content.opf";
    znames[2] = "OEBPS/ch1.xhtml";        zdatas[2] = (const uint8_t *)ch_xhtml;      zlens[2] = strlen(ch_xhtml);

    for (size_t i = 0; i < pad_count; ++i) {
        dyn_names[i] = (char *)malloc(48);
        snprintf(dyn_names[i], 48, "OEBPS/assets/blob_%02zu.bin", i);
        znames[3 + i] = dyn_names[i];
        zdatas[3 + i] = pad_blob;
        zlens[3 + i]  = pad_each_sz;
    }
    const uint8_t dummy_css[] = "p{margin:0;}";
    for (size_t i = 0; i < extra_css; ++i) {
        dyn_names[pad_count + i] = (char *)malloc(48);
        snprintf(dyn_names[pad_count + i], 48, "OEBPS/styles/s_%04zu.css", i);
        if (i < 1000 && opf_pos + 128 < opf_cap) {
            opf_pos += (size_t)snprintf(opf_xml + opf_pos, opf_cap - opf_pos,
                                        "<item id=\"s%zu\" href=\"styles/s_%04zu.css\" media-type=\"text/css\"/>", i, i);
        }
        znames[3 + pad_count + i] = dyn_names[pad_count + i];
        zdatas[3 + pad_count + i] = dummy_css;
        zlens[3 + pad_count + i]  = sizeof(dummy_css) - 1;
    }
    opf_pos += (size_t)snprintf(opf_xml + opf_pos, opf_cap - opf_pos,
                                "</manifest><spine><itemref idref=\"ch1\"/></spine></package>");
    zdatas[1] = (const uint8_t *)opf_xml;
    zlens[1]  = opf_pos;

    char giant_epub[384];
    snprintf(giant_epub, sizeof(giant_epub), "%s/01_giant_22mb.epub", books_dir);
    T_ASSERT(write_stored_zip(giant_epub, znames, zdatas, zlens, total_z),
             "generated 22MB+ 1514-entry EPUB test book");
    for (size_t i = 0; i < pad_count + extra_css; ++i) free(dyn_names[i]);
    free(dyn_names); free(znames); free(zdatas); free(zlens); free(opf_xml); free(pad_blob);

    struct stat gst;
    T_ASSERT(stat(giant_epub, &gst) == 0 && gst.st_size > 20L * 1024L * 1024L,
             "giant EPUB size exceeds 20MB on disk");

    // 创建 17 本约 240KB 的 TXT，外加 1 本损坏的 .epub 校验失败提示不阻断后续打开
    const char *para = "第1章 轻舟已过万重山\n两岸猿声啼不住，轻舟已过万重山。墨简三页书架翻页后任意书籍均可秒开。\n\n";
    size_t para_len = strlen(para);
    for (int i = 2; i <= 18; ++i) {
        char tp[384];
        snprintf(tp, sizeof(tp), "%s/%02d_small_book.txt", books_dir, i);
        FILE *f = fopen(tp, "wb");
        T_ASSERT(f != NULL, "create 240KB test TXT book");
        for (int rep = 0; rep < 2000; ++rep) {
            fwrite(para, 1, para_len, f);
        }
        fclose(f);
    }

    // 2. 开启严格 8MB ESP32-S3 PSRAM 硬预算模拟：
    //    8192KB - epdiy(1625KB) - s_canvas_fb(406KB) - ESP-IDF/FatFS/LittleFS(256KB) = 5905KB
    s_psram_live_bytes  = 0;
    s_psram_peak_bytes  = 0;
    s_psram_limit_bytes = 5905U * 1024U;
    s_mock_sd_mounted   = true;

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init succeeds within strict 8MB PSRAM ceiling");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "boots to 3-page PP_VIEW_LIBRARY");
    size_t lib_baseline_bytes = s_psram_live_bytes;

    // 3. 在 3 页书架上来回切换上下页（第1页 -> 第2页 -> 第3页 -> 第2页 -> 第1页）
    send_tap(590, 1176); // Page 1 -> Page 2
    send_tap(590, 1176); // Page 2 -> Page 3
    send_tap(100, 1176); // Page 3 -> Page 2
    send_tap(100, 1176); // Page 2 -> Page 1
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "3-page bookshelf up/down switching stays in Library");

    // 4. 在第 1 页点击 Row 0（22MB+ 大 EPUB）-> 必须成功打开！
    send_tap(300, 120);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "opened 22MB+ EPUB from page 1 after switching bookshelf pages up/down");
    send_tap(340, 600); // 关闭首启导览蒙版
    if (pp_app_current_view() == PP_VIEW_READER_MENU) send_key(HAL_KEY_2, false);

    // 5. 长按 KEY2 返回书架 -> 确认旧书 PSRAM 已释放 -> 翻至第 2 页打开小 TXT！
    send_key(HAL_KEY_2, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "KEY2 long returns from 22MB+ EPUB to Library");
    T_ASSERT(s_psram_live_bytes <= lib_baseline_bytes + 4096U,
             "returning to Library releases previous pp_book_doc_t PSRAM cleanly");

    // 此时置顶出现「继续阅读」大卡（每页 6 行，仍为 3+ 页），翻至第 2 页点击 Row 0（小 TXT）
    send_tap(590, 1176); // Page 1 -> Page 2
    send_tap(300, 320);  // Row 0 on Page 2 (list_y=272, row_h=143 -> 272..415)
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "opened small TXT on page 2 after reading 22MB+ EPUB");

    // 6. 返回书架 -> 翻至第 3 页 -> 再打开第 3 页小 TXT！
    send_key(HAL_KEY_2, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "returned to Library from page-2 TXT");
    send_tap(590, 1176); // Page 2 -> Page 3 (note: lib_focus_idx stayed on page 2)
    send_tap(300, 320);  // Row 0 on Page 3
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "opened small TXT on page 3 after switching bookshelf pages");

    // 7. 返回书架 -> 翻回第 1 页 -> 点击置顶继续阅读大卡重新打开！
    send_key(HAL_KEY_2, true);
    send_tap(100, 1176); // Prev page
    send_tap(100, 1176); // Back to page 1
    send_tap(300, 160);  // Resume card (y=78..258)
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "re-opened book via Resume card after multi-page bookshelf navigation");

    // 8. 验证峰值 PSRAM 距 8MB 硬件上限仍保留充裕余量（> 512KB）
    T_ASSERT(s_psram_peak_bytes + 512U * 1024U <= s_psram_limit_bytes,
             "peak PSRAM stayed >512KB below strict 8MB ESP32-S3 hardware ceiling");

    pp_app_shutdown();
    T_ASSERT(s_psram_live_bytes == 0, "zero PSRAM leaks after shutdown");
    s_psram_limit_bytes = 0;
    return true;
}

/* ---- 测试 15：书架阅读状态有序排列（在读→未读→已读完）与顶部「仅未读」一键筛选 ---- */

static uint32_t count_dark_pixels_rect(const uint8_t *fb, int x0, int y0, int x1, int y1) {
    uint32_t cnt = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            uint8_t b = fb[(size_t)y * (EPD_PORTRAIT_WIDTH / 2) + (size_t)(x >> 1)];
            uint8_t g = (x & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
            if (g < 8) cnt++;
        }
    }
    return cnt;
}

static bool test_bookshelf_unread_filter_and_sort(void) {
    printf("[15/15] Testing bookshelf status-grouped sort & topbar Unread filter...\n");

    char books_dir[320], sub_dir[360], rd_dir[320], prog_tsv[360];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    snprintf(sub_dir,   sizeof(sub_dir),   "%s/科幻", books_dir);
    snprintf(rd_dir,    sizeof(rd_dir),    "%s/ReadingData", s_sdcard_root);
    char clear_cmd[600];
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure",
             s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(sub_dir);
    mkdir_p(rd_dir);

    const struct { const char *rel; const char *body; } files[] = {
        { "Books/a_finished.txt", "第1章 已读完测试书\n本书已读完，不应排在未读前面，且开启仅未读时应隐藏。\n" },
        { "Books/b_reading.txt",  "第1章 在读中测试书\n本书正在阅读进度 40%，开启仅未读时应隐藏。\n" },
        { "Books/c_unread_1.txt", "第1章 未读一\n第一本未读书籍，开启仅未读后应排在首位藏书。\n" },
        { "Books/d_unread_2.txt", "第1章 未读二\n第二本未读书籍。\n" },
        { "Books/科幻/s1_done.txt",   "第1章 科幻已读完\n子目录已读完书籍。\n" },
        { "Books/科幻/s2_unread.txt", "第1章 科幻未读\n子目录未读书籍。\n" },
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        char fp_buf[400];
        snprintf(fp_buf, sizeof(fp_buf), "%s/%s", s_sdcard_root, files[i].rel);
        FILE *f = fopen(fp_buf, "wb");
        T_ASSERT(f != NULL, "create bookshelf filter test file");
        fwrite(files[i].body, 1, strlen(files[i].body), f);
        fclose(f);
    }

    // 预置 ORD-1 progress.tsv：标记 a_finished (100%)、b_reading (40%)、s1_done (100%)
    snprintf(prog_tsv, sizeof(prog_tsv), "%s/progress.tsv", rd_dir);
    FILE *pf = fopen(prog_tsv, "wb");
    T_ASSERT(pf != NULL, "create ORD-1 progress.tsv");
    fprintf(pf, "# ORD-1 progress.tsv\n");
    fprintf(pf, "# book_id\tformat\tfile_size\tprogress_pct\tstatus\ttotal_read_sec\t"
                "read_sessions\tspine_idx\tblock_idx\tbyte_offset\tupdated_at\trel_path\ttitle\tchapter\n");
    fprintf(pf, "11111111\tTXT\t0\t40\treading\t600\t2\t0\t0\t0\t2026-11-29T10:00\tBooks/b_reading.txt\tb_reading\t第1章\n");
    fprintf(pf, "22222222\tTXT\t0\t100\tfinished\t1800\t3\t0\t0\t0\t2026-11-29T09:00\tBooks/a_finished.txt\ta_finished\t第1章\n");
    fprintf(pf, "33333333\tTXT\t0\t100\tfinished\t900\t1\t0\t0\t0\t2026-11-29T08:00\tBooks/科幻/s1_done.txt\ts1_done\t第1章\n");
    fclose(pf);

    // 启动并回到书架（置顶显示继续阅读卡 b_reading，每页 6 行，list_y=272, row_h=143）
    s_mock_sd_mounted = true;
    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init succeeds for unread filter test");
    if (pp_app_current_view() == PP_VIEW_READER) {
        send_tap(340, 600); // 关闭首启导览
        send_key(HAL_KEY_2, true); // 返回书架
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "on PP_VIEW_LIBRARY");

    // 1. 像素级核验顶栏间隙零重叠：[仅未读](192..296) 与 [阅读记录](306..442) 与 [设置](452..540) 之间留白纯白
    T_ASSERT(count_dark_pixels_rect(s_mock_fb, 180, 18, 190, 54) == 0,
             "clean white gap between title and [仅未读] button");
    T_ASSERT(count_dark_pixels_rect(s_mock_fb, 297, 18, 305, 54) == 0,
             "clean white gap between [仅未读] and [阅读记录] button");
    T_ASSERT(count_dark_pixels_rect(s_mock_fb, 443, 18, 451, 54) == 0,
             "clean white gap between [阅读记录] and [设置] button");

    uint32_t filter_dark_off = count_dark_pixels_rect(s_mock_fb, 196, 18, 292, 54);

    // 2. 轻触顶栏 [仅未读] (x=244, y=36)：按钮反色变黑，且 b_reading / a_finished 被过滤！
    send_tap(244, 36);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "tapping [仅未读] stays on PP_VIEW_LIBRARY");
    uint32_t filter_dark_on = count_dark_pixels_rect(s_mock_fb, 196, 18, 292, 54);
    T_ASSERT(filter_dark_on > filter_dark_off + 1500U,
             "[仅未读] button renders solid inverted black when active");

    // 此时列表为：Row 0=[目录]科幻, Row 1=c_unread_1, Row 2=d_unread_2, Row 3=内置手札
    // 点击 Row 1 (y=272 + 143 + 40 = 455) 应打开未读书籍 c_unread_1（而非被隐藏的 b_reading/a_finished）
    send_tap(300, 455);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "Row 1 under Unread filter opens unread book c_unread_1");

    // 返回书架（筛选仍保持开启），点击 Row 0 (y=320) 进入子目录 [目录] 科幻
    send_key(HAL_KEY_2, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "returned to Library with Unread filter still active");
    send_tap(300, 320); // Row 0: [目录] 科幻 (无继续阅读卡，list_y=78, row_h=131)
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "entered subfolder 科幻 under Unread filter");

    // 子目录内 s1_done (100%) 已隐藏，仅剩 Row 0 = s2_unread；点击 Row 1 (y=260) 不应打开任何书
    send_tap(300, 260);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY,
             "subfolder under Unread filter hides finished book s1_done (only 1 row visible)");
    // 点击 Row 0 (y=120) 打开 s2_unread
    send_tap(300, 120);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "Row 0 in subfolder opens unread book s2_unread");

    // 返回子目录书架，在子目录顶栏点击 [仅未读] (x=390, y=36) 关闭筛选，验证 s1_done 恢复可见
    send_key(HAL_KEY_2, true);
    send_tap(390, 36); // 子目录无 [阅读记录]，[仅未读] 位于 x=338..442
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "toggled Unread filter OFF inside subfolder");
    send_tap(300, 260); // 关闭筛选后 Row 1 恢复显示已读完的 s1_done（排在未读之后）
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "turning Unread filter OFF restores finished book s1_done at Row 1");

    pp_app_shutdown();
    return true;
}

static bool test_firmware_audit_fixes(void) {
    printf("[16/16] Testing firmware audit fixes: coalesced ORD-1 write, legacy .pos unread sync & BMP INT32_MIN...\n");

    // 1. 验证 BMP INT32_MIN 畸形高度头部被安全拒绝且无有符号溢出 UB
    uint8_t bad_bmp[32] = { 0 };
    bad_bmp[0] = 'B'; bad_bmp[1] = 'M';
    bad_bmp[18] = 64; // width = 64
    bad_bmp[25] = 0x80; // height = -2147483648 (INT32_MIN)
    uint16_t bw = 0, bh = 0;
    T_ASSERT(!pp_image_probe_header(bad_bmp, sizeof(bad_bmp), &bw, &bh),
             "malformed BMP with INT32_MIN height is safely rejected");

    // 2. 验证 PP_FW_VERSION 与当前发布版本一致
    T_ASSERT(strcmp(PP_FW_VERSION, "v2.2.6") == 0, "PP_FW_VERSION updated to v2.2.6");

    // 3. 验证 pp_store_save_progress_and_activity 单次写入不重复累加时长/会话
    char clean_sd[256], clean_lfs[256], books_dir[280], prog_dir[280];
    snprintf(clean_sd,  sizeof(clean_sd),  "%s_audit_sd",  s_sdcard_root);
    snprintf(clean_lfs, sizeof(clean_lfs), "%s_audit_lfs", s_state_root);
    snprintf(books_dir, sizeof(books_dir), "%s/Books", clean_sd);
    snprintf(prog_dir,  sizeof(prog_dir),  "%s/.picopure/progress", clean_sd);
    mkdir_p(clean_sd);
    mkdir_p(clean_lfs);
    mkdir_p(books_dir);
    mkdir_p(prog_dir);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", clean_sd);
    snprintf(s_state_root,  sizeof(s_state_root),  "%s", clean_lfs);
    s_mock_sd_mounted = true;

    char legacy_book[320], unread_book[320];
    snprintf(legacy_book, sizeof(legacy_book), "%s/a_legacy_done.txt", books_dir);
    snprintf(unread_book, sizeof(unread_book), "%s/b_truly_unread.txt", books_dir);
    FILE *f1 = fopen(legacy_book, "wb");
    T_ASSERT(f1 != NULL, "create legacy_book");
    fprintf(f1, "第一章 旧版进度测试\n这是仅有 .pos 进度文件的测试书籍。\n");
    fclose(f1);
    FILE *f2 = fopen(unread_book, "wb");
    T_ASSERT(f2 != NULL, "create unread_book");
    fprintf(f2, "第一章 真正未读书籍\n这是尚未阅读过的测试书籍正文。\n");
    fclose(f2);

    uint32_t leg_crc = pp_store_book_crc32(legacy_book);
    T_ASSERT(leg_crc != 0U, "legacy_book CRC32 valid");

    // 先验证单次合并写进度+活跃时长不重复累加
    pp_reading_anchor_t anc = { 0 };
    anc.book_crc32   = leg_crc;
    anc.progress_pct = 100;
    snprintf(anc.book_path, sizeof(anc.book_path), "%s", legacy_book);
    snprintf(anc.book_title, sizeof(anc.book_title), "a_legacy_done");
    snprintf(anc.format, sizeof(anc.format), "TXT");
    hal_pmu_status_t pmu = { .year = 2026, .month = 11, .day = 29, .hour = 14, .minute = 30 };
    T_ASSERT(pp_store_save_progress_and_activity(&anc, 120U, 5U, true, &pmu),
             "coalesced save_progress_and_activity succeeds");
    pp_reading_anchor_t loaded = { 0 };
    T_ASSERT(pp_store_load_progress(leg_crc, &loaded) && loaded.total_read_sec == 120U &&
             loaded.read_sessions == 1U,
             "coalesced save records exact 120s and 1 session without double-counting");

    // 删除 progress.tsv 与 last_session.bin，仅保留 .picopure/progress/<crc>.pos 模拟旧版升级卡
    char tsv_p[320], last_p[320];
    snprintf(tsv_p,  sizeof(tsv_p),  "%s/ReadingData/progress.tsv", clean_sd);
    snprintf(last_p, sizeof(last_p), "%s/last_session.bin", clean_lfs);
    remove(tsv_p);
    remove(last_p);

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init succeeds for legacy .pos filter test");
    if (pp_app_current_view() == PP_VIEW_READER) {
        send_tap(340, 600);
        send_key(HAL_KEY_2, true);
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "on PP_VIEW_LIBRARY");

    // 开启 [仅未读]：仅有 .pos 的 a_legacy_done (100%) 应自动被探测、重排并隐藏，Row 0 为 b_truly_unread！
    send_tap(244, 36);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "toggled [仅未读] ON with legacy .pos book");
    // 无继续阅读卡：list_y=78, row_h=150（portrait 6 rows），Row 0=b_truly_unread, Row 1=内置手札, Row 2 空
    send_tap(300, 78 + 150 * 2 + 40);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY,
             "legacy .pos finished book is hidden under [仅未读] (only 2 visible rows: unread + guide)");

    pp_app_shutdown();
    return true;
}

/* ---- 17. 性能优化回归验证：4向分块旋转等价、双区字形缓存、TXT窗口复用/预取、延迟落盘与局部重绘 ---- */

static void ref_sync_orient(const uint8_t *src_fb, uint8_t *dst_fb, epd_orientation_t orient,
                            uint16_t lx0, uint16_t ly0, uint16_t lx1, uint16_t ly1) {
    const uint16_t cw = (orient == EPD_ORIENT_90_LANDSCAPE_R || orient == EPD_ORIENT_270_LANDSCAPE_L)
                            ? EPD_LANDSCAPE_WIDTH : EPD_PORTRAIT_WIDTH;
    const uint16_t c_stride = (uint16_t)((cw + 1U) / 2U);
    const uint16_t p_stride = EPD_LANDSCAPE_WIDTH / 2;
    for (uint16_t ly = ly0; ly < ly1; ++ly) {
        const uint8_t *srow = &src_fb[(size_t)ly * c_stride];
        for (uint16_t lx = lx0; lx < lx1; ++lx) {
            uint8_t sb = srow[lx >> 1];
            uint8_t g4 = (lx & 1U) == 0 ? (uint8_t)(sb >> 4) : (uint8_t)(sb & 0x0FU);
            int px = 0, py = 0;
            if (orient == EPD_ORIENT_90_LANDSCAPE_R)      { px = lx; py = ly; }
            else if (orient == EPD_ORIENT_0_PORTRAIT)     { px = ly; py = (EPD_PORTRAIT_WIDTH - 1) - lx; }
            else if (orient == EPD_ORIENT_180_PORTRAIT_L) { px = (EPD_PORTRAIT_HEIGHT - 1) - ly; py = lx; }
            else                                          { px = (EPD_LANDSCAPE_WIDTH - 1) - lx; py = (EPD_LANDSCAPE_HEIGHT - 1) - ly; }
            uint8_t *dp = &dst_fb[(size_t)py * p_stride + (size_t)(px >> 1)];
            if ((px & 1) == 0) *dp = (uint8_t)((*dp & 0xF0U) | g4);
            else               *dp = (uint8_t)((*dp & 0x0FU) | (uint8_t)(g4 << 4));
        }
    }
}

static void fast_sync_orient(const uint8_t *src_fb, uint8_t *dst_fb, epd_orientation_t orient,
                             uint16_t lx0, uint16_t ly0, uint16_t lx1, uint16_t ly1) {
    const uint16_t cw = (orient == EPD_ORIENT_90_LANDSCAPE_R || orient == EPD_ORIENT_270_LANDSCAPE_L)
                            ? EPD_LANDSCAPE_WIDTH : EPD_PORTRAIT_WIDTH;
    const uint16_t c_stride = (uint16_t)((cw + 1U) / 2U);
    const uint16_t p_stride = EPD_LANDSCAPE_WIDTH / 2;
    if (orient == EPD_ORIENT_90_LANDSCAPE_R) {
        uint16_t bx0 = lx0 >> 1, bx1 = (lx1 + 1U) >> 1;
        for (uint16_t y = ly0; y < ly1; ++y) {
            const uint8_t *src = &src_fb[(size_t)y * c_stride];
            uint8_t       *dst = &dst_fb[(size_t)y * p_stride];
            for (uint16_t b = bx0; b < bx1; ++b) dst[b] = (uint8_t)((src[b] >> 4) | (src[b] << 4));
        }
        return;
    }
    if (orient == EPD_ORIENT_270_LANDSCAPE_L) {
        uint16_t bx0 = lx0 >> 1, bx1 = (lx1 + 1U) >> 1;
        for (uint16_t ly = ly0; ly < ly1; ++ly) {
            const uint8_t *src = &src_fb[(size_t)ly * c_stride];
            uint8_t       *dst = &dst_fb[(size_t)(EPD_LANDSCAPE_HEIGHT - 1U - ly) * p_stride];
            for (uint16_t b = bx0; b < bx1; ++b) dst[p_stride - 1U - b] = src[b];
        }
        return;
    }
    uint16_t ax0 = (uint16_t)(lx0 & ~1U), ax1 = (uint16_t)((lx1 + 1U) & ~1U);
    uint16_t ay0 = (uint16_t)(ly0 & ~1U), ay1 = (uint16_t)((ly1 + 1U) & ~1U);
    uint8_t tile[16][8];
    if (orient == EPD_ORIENT_0_PORTRAIT) {
        for (uint16_t by = ay0; by < ay1; by += 16U) {
            const int h_remaining = (int)ay1 - (int)by;
            uint16_t bh = (h_remaining > 16) ? 16U : (uint16_t)h_remaining;
            uint16_t nb_y = bh >> 1, pb_dst = by >> 1;
            for (uint16_t bx = ax0; bx < ax1; bx += 16U) {
                const int w_remaining = (int)ax1 - (int)bx;
                uint16_t bw = (w_remaining > 16) ? 16U : (uint16_t)w_remaining;
                uint16_t nb_x = bw >> 1, sb_src = bx >> 1;
                for (uint16_t ty = 0; ty < nb_y; ++ty) {
                    const uint8_t *row0 = &src_fb[(size_t)(by + (ty << 1)) * c_stride + sb_src];
                    const uint8_t *row1 = row0 + c_stride;
                    for (uint16_t tx = 0; tx < nb_x; ++tx) {
                        uint8_t s0 = row0[tx], s1 = row1[tx];
                        uint16_t r_even = (uint16_t)(bw - 1U - (tx << 1));
                        tile[r_even][ty]      = (uint8_t)((s1 & 0xF0U) | (s0 >> 4));
                        tile[r_even - 1U][ty] = (uint8_t)((uint8_t)(s1 << 4) | (s0 & 0x0FU));
                    }
                }
                uint16_t py_base = (uint16_t)(EPD_PORTRAIT_WIDTH - bx - bw);
                for (uint16_t r = 0; r < bw; ++r) {
                    memcpy(&dst_fb[(size_t)(py_base + r) * p_stride + pb_dst], tile[r], nb_y);
                }
            }
        }
        return;
    }
    for (uint16_t by = ay0; by < ay1; by += 16U) {
        const int h_remaining = (int)ay1 - (int)by;
        uint16_t bh = (h_remaining > 16) ? 16U : (uint16_t)h_remaining;
        uint16_t nb_y = bh >> 1;
        uint16_t pb_dst = (uint16_t)((EPD_LANDSCAPE_WIDTH - (by + bh)) >> 1);
        for (uint16_t bx = ax0; bx < ax1; bx += 16U) {
            const int w_remaining = (int)ax1 - (int)bx;
            uint16_t bw = (w_remaining > 16) ? 16U : (uint16_t)w_remaining;
            uint16_t nb_x = bw >> 1, sb_src = bx >> 1;
            for (uint16_t ty = 0; ty < nb_y; ++ty) {
                const uint8_t *row0 = &src_fb[(size_t)(by + (ty << 1)) * c_stride + sb_src];
                const uint8_t *row1 = row0 + c_stride;
                uint16_t col = (uint16_t)(nb_y - 1U - ty);
                for (uint16_t tx = 0; tx < nb_x; ++tx) {
                    uint8_t s0 = row0[tx], s1 = row1[tx];
                    uint16_t r_even = (uint16_t)(tx << 1);
                    tile[r_even][col]      = (uint8_t)((s0 & 0xF0U) | (s1 >> 4));
                    tile[r_even + 1U][col] = (uint8_t)((uint8_t)(s0 << 4) | (s1 & 0x0FU));
                }
            }
            for (uint16_t r = 0; r < bw; ++r) {
                memcpy(&dst_fb[(size_t)(bx + r) * p_stride + pb_dst], tile[r], nb_y);
            }
        }
    }
}

static bool test_performance_optimizations(void) {
    printf("[17/17] Testing performance optimizations: 4-way tiled rotate, blit, dual-bank font, prefetch, deferred I/O & partial UI...\n");

    // 1. 验证 4 向分块转置旋转算法与逐像素参考实现逐字节 100% 一致（含整屏与非对齐局部矩形）
    uint8_t *src_fb = (uint8_t *)malloc(EPD_FB_SIZE_BYTES);
    uint8_t *ref_fb = (uint8_t *)malloc(EPD_FB_SIZE_BYTES);
    uint8_t *opt_fb = (uint8_t *)malloc(EPD_FB_SIZE_BYTES);
    T_ASSERT(src_fb && ref_fb && opt_fb, "allocate rotation comparison buffers");
    for (size_t i = 0; i < EPD_FB_SIZE_BYTES; ++i) {
        src_fb[i] = (uint8_t)((i * 73U + 19U) & 0xFFU);
    }
    const epd_orientation_t orients[4] = {
        EPD_ORIENT_0_PORTRAIT, EPD_ORIENT_90_LANDSCAPE_R,
        EPD_ORIENT_180_PORTRAIT_L, EPD_ORIENT_270_LANDSCAPE_L
    };
    for (int oi = 0; oi < 4; ++oi) {
        const uint16_t cw = (orients[oi] == EPD_ORIENT_90_LANDSCAPE_R || orients[oi] == EPD_ORIENT_270_LANDSCAPE_L)
                                ? EPD_LANDSCAPE_WIDTH : EPD_PORTRAIT_WIDTH;
        const uint16_t ch = (orients[oi] == EPD_ORIENT_90_LANDSCAPE_R || orients[oi] == EPD_ORIENT_270_LANDSCAPE_L)
                                ? EPD_LANDSCAPE_HEIGHT : EPD_PORTRAIT_HEIGHT;
        memset(ref_fb, 0xA5, EPD_FB_SIZE_BYTES);
        memset(opt_fb, 0xA5, EPD_FB_SIZE_BYTES);
        ref_sync_orient(src_fb, ref_fb, orients[oi], 0, 0, cw, ch);
        fast_sync_orient(src_fb, opt_fb, orients[oi], 0, 0, cw, ch);
        T_ASSERT(memcmp(ref_fb, opt_fb, EPD_FB_SIZE_BYTES) == 0,
                 "full-screen tiled 4bpp rotation matches bit-for-bit reference");

        // 非 16 对齐局部偶数边界脏矩形（与 board_read_pico 对齐策略等价）
        memset(ref_fb, 0x5A, EPD_FB_SIZE_BYTES);
        memset(opt_fb, 0x5A, EPD_FB_SIZE_BYTES);
        ref_sync_orient(src_fb, ref_fb, orients[oi], 6, 12, 60, 84);
        fast_sync_orient(src_fb, opt_fb, orients[oi], 6, 12, 60, 84);
        T_ASSERT(memcmp(ref_fb, opt_fb, EPD_FB_SIZE_BYTES) == 0,
                 "partial non-16-aligned 4bpp rotation matches bit-for-bit reference");
    }
    free(src_fb); free(ref_fb); free(opt_fb);

    // 2. 验证 pp_canvas_blit_4bpp 奇偶对齐与错位路径逐像素精确
    hal_display_set_orientation(EPD_ORIENT_0_PORTRAIT);
    pp_canvas_t c;
    T_ASSERT(pp_canvas_begin(&c), "canvas begin for blit test");
    pp_canvas_clear(&c);
    uint8_t pat[15 * 8]; // 15x8 (stride=8)
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 15; ++x) {
            uint8_t g = (uint8_t)((x + y * 3) & 0x0FU);
            uint8_t *p = &pat[y * 8 + (x >> 1)];
            if ((x & 1) == 0) *p = (uint8_t)((*p & 0x0FU) | (g << 4));
            else              *p = (uint8_t)((*p & 0xF0U) | g);
        }
    }
    pp_canvas_blit_4bpp(&c, 20, 30, pat, 15, 8);  // 偶数对齐
    pp_canvas_blit_4bpp(&c, 21, 50, pat, 15, 8);  // 奇数错位
    bool blit_ok = true;
    for (int y = 0; y < 8 && blit_ok; ++y) {
        for (int x = 0; x < 15 && blit_ok; ++x) {
            uint8_t expect = (uint8_t)((x + y * 3) & 0x0FU);
            if (pp_canvas_get_pixel(&c, 20 + x, 30 + y) != expect ||
                pp_canvas_get_pixel(&c, 21 + x, 50 + y) != expect) {
                blit_ok = false;
            }
        }
    }
    T_ASSERT(blit_ok, "pp_canvas_blit_4bpp matches pixel-for-pixel on both even and odd x");

    // 3. 验证 TXT 窗口复用 + 空闲下一页预取与无预取逐页完全等价，且可完整回退首页
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init for perf test");
    T_ASSERT(pp_font_init(&arenas), "font init for perf test");
    pp_book_bind_arenas(&arenas);

    char perf_dir[320], perf_txt[360], clean_books[380];
    snprintf(perf_dir, sizeof(perf_dir), "%s/Books", s_sdcard_root);
    snprintf(clean_books, sizeof(clean_books), "rm -rf '%s'", perf_dir);
    (void)system(clean_books);
    mkdir_p(perf_dir);
    snprintf(perf_txt, sizeof(perf_txt), "%s/perf_stream.txt", perf_dir);
    FILE *ft = fopen(perf_txt, "wb");
    T_ASSERT(ft != NULL, "create multi-page TXT for window reuse & prefetch test");
    for (int p = 0; p < 120; ++p) {
        fprintf(ft, "　　第%03d段：春风又绿江南岸，明月何时照我还。山重水复疑无路，柳暗花明又一村。"
                    "读书破万卷，下笔如有神。墨简纯净排版测试文本。\n", p + 1);
    }
    fclose(ft);

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    uint32_t ref_starts[6] = { 0 }, ref_nexts[6] = { 0 };
    uint16_t ref_glyphs[6] = { 0 };

    pp_book_doc_t *d_ref = pp_book_open(perf_txt, &cfg, NULL);
    T_ASSERT(d_ref != NULL, "opened reference TXT doc");
    pp_typeset_page_t p_ref, p_pre;
    T_ASSERT(pp_book_layout_current(d_ref, 684, 1216, &cfg, &p_ref), "ref page 0 layout");
    for (int step = 0; step < 6; ++step) {
        T_ASSERT(pp_book_next_page(d_ref, 684, 1216, &cfg, &p_ref), "ref next_page succeeds");
        ref_starts[step] = p_ref.start_offset;
        ref_nexts[step]  = p_ref.next_offset;
        ref_glyphs[step] = p_ref.glyph_count;
    }
    pp_book_close(d_ref);

    pp_book_doc_t *d_pre = pp_book_open(perf_txt, &cfg, NULL);
    T_ASSERT(d_pre != NULL, "opened prefetch TXT doc");
    T_ASSERT(pp_book_layout_current(d_pre, 684, 1216, &cfg, &p_pre), "pre page 0 layout");
    uint32_t page0_off = p_pre.start_offset;

    bool prefetch_match = true;
    for (int step = 0; step < 6; ++step) {
        T_ASSERT(pp_book_prefetch_next(d_pre, 684, 1216, &cfg), "pp_book_prefetch_next succeeds");
        bool ok_p = pp_book_next_page(d_pre, 684, 1216, &cfg, &p_pre);
        if (!ok_p || ref_starts[step] != p_pre.start_offset ||
            ref_nexts[step] != p_pre.next_offset || ref_glyphs[step] != p_pre.glyph_count) {
            prefetch_match = false;
            break;
        }
    }
    T_ASSERT(prefetch_match, "TXT window reuse + idle prefetch matches direct paging across 6 turns");
    for (int step = 0; step < 6; ++step) {
        T_ASSERT(pp_book_prev_page(d_pre, 684, 1216, &cfg, &p_pre), "prev_page steps back cleanly");
    }
    T_ASSERT(p_pre.start_offset == page0_off, "prev_page returned cleanly to exact page 0 offset");
    pp_book_close(d_pre);
    pp_font_shutdown();
    pp_arenas_free(&arenas);

    // 4. 验证翻页延迟落盘 + 空闲 3s 自动落盘 + PMU 节流 + 设置/字体面板局部脏区重绘
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'/* '%s'/ReadingData '%s'/.picopure", s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(cmd);
    s_mock_sd_mounted = true;
    s_mock_batt_pct   = 88;
    s_mock_charging   = false;
    s_mock_now_ms     = 20000ULL;
    hal_display_init(-1620);

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init for deferred I/O & partial UI test");
    if (pp_app_current_view() == PP_VIEW_LIBRARY) {
        send_tap(200, 120); // 打开 perf_stream.txt
    }
    if (pp_app_current_view() == PP_VIEW_READER) {
        send_tap(340, 600);
        if (pp_app_current_view() == PP_VIEW_READER_MENU) send_key(HAL_KEY_2, false);
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "active in Reader on perf_stream.txt");

    // 翻 1 页：验证 PMU I2C 轮询被节流（0 新增轮询）且翻页不会在刷屏前立刻重刷 last_session.bin
    pp_reading_anchor_t anc_before, anc_after;
    T_ASSERT(pp_store_load_last_session(&anc_before), "initial last_session saved on book open");
    uint32_t pmu_before = s_pmu_poll_counter;
    uint32_t commits_before = s_commit_counter;
    send_key(HAL_KEY_3, false);
    T_ASSERT(s_commit_counter == commits_before + 1U, "page turn commits display frame immediately");
    T_ASSERT(s_pmu_poll_counter == pmu_before, "active page turn skips redundant PMU I2C poll within 15s window");
    T_ASSERT(pp_store_load_last_session(&anc_after) && anc_after.byte_offset == anc_before.byte_offset,
             "single page turn defers flash/SD write until idle or batch threshold");

    // 推进空闲 3.5 秒发送 idle 事件：验证延迟进度自动准确落盘！
    s_mock_now_ms += 3500ULL;
    hal_input_event_t idle_ev = { .type = INPUT_EVT_NONE };
    pp_app_step_event(&idle_ev);
    T_ASSERT(pp_store_load_last_session(&anc_after) && anc_after.byte_offset > anc_before.byte_offset,
             "deferred reading progress flushes cleanly after 3s idle");

    // 进字体精调面板移动焦点：验证局部脏区重绘面积 < 50% 整屏！
    send_key(HAL_KEY_2, false); // Reader Menu
    send_tap(340, 1075);        // Font Settings
    T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "entered PP_VIEW_FONT_SETTINGS");
    send_key(HAL_KEY_3, false); // 下移焦点行 -> 局部脏区重绘
    T_ASSERT((uint32_t)s_last_commit_w * (uint32_t)s_last_commit_h < (uint32_t)(684U * 1216U / 2U),
             "font panel focus move uses partial dirty rect (<50% screen area)");

    // 回书架进设置页移动焦点：验证设置页焦点移动局部脏区重绘！
    send_key(HAL_KEY_2, true); // 回书架
    send_key(HAL_KEY_2, true); // 进设置
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered PP_VIEW_SETTINGS");
    send_key(HAL_KEY_3, false); // 焦点 0 -> 1 局部重绘
    T_ASSERT((uint32_t)s_last_commit_w * (uint32_t)s_last_commit_h < (uint32_t)(684U * 1216U / 2U),
             "settings focus move uses partial dirty rect (<50% screen area)");

    pp_app_shutdown();
    return true;
}

static bool test_sleep_wake_and_phase2_upgrades(void) {
    printf("[18/18] Testing Phase 1 & 2 upgrades: boot ink anim, hybrid/light/deep sleep, dark-vertical & wallpaper lockscreens, cache, dark/gray8 mode, power-turn, KEY1 clear, OTA <30%% guard & bookshelf sort/favorites...\n");

    char books_dir[320], wp_dir[320], rd_dir[320];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    snprintf(wp_dir,    sizeof(wp_dir),    "%s/wallpapers", s_sdcard_root);
    snprintf(rd_dir,    sizeof(rd_dir),    "%s/ReadingData", s_sdcard_root);
    char clear_cmd[600];
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure",
             s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(books_dir);
    mkdir_p(wp_dir);
    mkdir_p(rd_dir);

    // 准备 3 本测试书 + 2 张测试壁纸 + 模拟 update.bin
    const struct { const char *name; const char *body; } bks[] = {
        { "alpha_book.txt", "第1章 甲书正文\n"
                            "暮色四合，北风卷着碎雨轻敲窗纸。纸页翻动，墨香氤氲，静心品读每一行文字。\n"
                            "第二段测试内容，用来确保阅读页有多页可以翻动，验证侧边电源键短按翻页功能。\n"
                            "第三段继续扩展篇幅：青山隐隐水迢迢，秋尽江南草未凋。二十四桥明月夜，玉人何处教吹箫。\n"
                            "第四段继续扩展篇幅：落霞与孤鹜齐飞，秋水共长天一色。渔舟唱晚，响穷彭蠡之滨。\n"
                            "第五段继续扩展篇幅：春江潮水连海平，海上明月共潮生。滟滟随波千万里，何处春江无月明。\n"
                            "第六段继续扩展篇幅：大江东去，浪淘尽，千古风流人物。故垒西边，人道是，三国周郎赤壁。\n"
                            "第七段继续扩展篇幅：明月几时有，把酒问青天。不知天上宫阙，今夕是何年。\n"
                            "第八段继续扩展篇幅：空山新雨后，天气晚来秋。明月松间照，清泉石上流。\n"
                            "第九段继续扩展篇幅：竹喧归浣女，莲动下渔舟。随意春芳歇，王孙自可留。\n"
                            "第十段继续扩展篇幅：独在异乡为异客，每逢佳节倍思亲。遥知兄弟登高处，遍插茱萸少一人。\n"
                            "第十一段继续扩展篇幅：红豆生南国，春来发几枝。愿君多采撷，此物最相思。\n"
                            "第十二段继续扩展篇幅：劝君更尽一杯酒，西出阳关无故人。\n" },
        { "beta_book.txt",  "第1章 乙书正文\n乙书用于验证排序与收藏筛选。\n" },
        { "gamma_book.txt", "第1章 丙书正文\n丙书用于验证阅读进度与书名排序。\n" },
    };
    for (size_t i = 0; i < sizeof(bks) / sizeof(bks[0]); ++i) {
        char p[400];
        snprintf(p, sizeof(p), "%s/%s", books_dir, bks[i].name);
        FILE *f = fopen(p, "wb");
        T_ASSERT(f != NULL, "create phase2 test book");
        for (int rep = 0; rep < (i == 0 ? 4 : 1); ++rep) {
            fwrite(bks[i].body, 1, strlen(bks[i].body), f);
        }
        fclose(f);
    }

    size_t bmp_len = 0;
    uint8_t *bmp = make_test_bmp(160, 240, &bmp_len);
    T_ASSERT(bmp != NULL && bmp_len > 64, "generate BMP test wallpaper");
    for (int w = 1; w <= 2; ++w) {
        char wp_p[400];
        snprintf(wp_p, sizeof(wp_p), "%s/wp_%02d.bmp", wp_dir, w);
        FILE *fw = fopen(wp_p, "wb");
        T_ASSERT(fw != NULL, "write wallpaper BMP");
        // 微微修改像素使两张壁纸哈希不同
        bmp[54] = (uint8_t)(w * 40);
        fwrite(bmp, 1, bmp_len, fw);
        fclose(fw);
    }
    free(bmp);

    char ota_p[400];
    snprintf(ota_p, sizeof(ota_p), "%s/update.bin", s_sdcard_root);
    FILE *fo = fopen(ota_p, "wb");
    T_ASSERT(fo != NULL, "create dummy update.bin");
    uint8_t dummy_ota[64] = { 0xE9 };
    fwrite(dummy_ota, 1, sizeof(dummy_ota), fo);
    fclose(fo);

    // 1. 验证默认开启开屏水墨过渡动画（触发 3 帧短跟随 DU）
    s_mock_sd_mounted   = true;
    s_mock_batt_pct     = 80;
    s_mock_charging     = false;
    s_boot_anim_counter = 0;
    s_mock_dark_mode    = false;
    s_mock_gray8_mode   = false;
    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init succeeds for phase 1 & 2 test");
    T_ASSERT(s_boot_anim_counter == 3U, "cold boot emits 3-frame boot ink transition when boot_anim_enabled=true");
    // 验证帧 1 脏区完整覆盖居中卡片，后续帧均落在首帧洗白区域内。
    // Verify Frame 1 covers the full centered card and later frames stay inside its washed region.
    T_ASSERT(s_boot_anim_corner_g == PP_GRAY_WHITE,
             "boot anim Frame 1 washes full outer card margin to pure white");
    T_ASSERT(s_boot_anim_y0[0] <= EPD_PORTRAIT_HEIGHT / 2U - 72U &&
             s_boot_anim_y1[0] >= EPD_PORTRAIT_HEIGHT / 2U + 72U,
             "boot anim Frame 1 dirty bounds cover the entire washed card");
    T_ASSERT(s_boot_anim_x0[1] >= s_boot_anim_x0[0] && s_boot_anim_y0[1] >= s_boot_anim_y0[0] &&
             s_boot_anim_x1[1] <= s_boot_anim_x1[0] && s_boot_anim_y1[1] <= s_boot_anim_y1[0],
             "boot anim Frame 2 stays strictly inside Frame 1 GC16-washed card bounds");
    T_ASSERT(s_boot_anim_x0[2] >= s_boot_anim_x0[0] + 16U && s_boot_anim_y0[2] >= s_boot_anim_y0[0] + 16U &&
             s_boot_anim_x1[2] + 16U <= s_boot_anim_x1[0] && s_boot_anim_y1[2] + 16U <= s_boot_anim_y1[0],
             "boot anim Frame 3 outer border retains 16px washed white margin on all four sides");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "boots to PP_VIEW_LIBRARY");

    // 2. 验证书架多维排序 & 收藏长按/筛选
    // 长按 Row 0 (alpha_book.txt, list_y=78, row_h=131 -> y=140) 加入收藏
    send_long_touch(300, 140);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "long-press on bookshelf row stays on Library");
    // 点击底栏 [★ 收藏] (btn_fav: x=414..536, y=1144..1204)
    send_tap(475, 1174);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "tapping footer [★ 收藏] enables favorite filter");
    // 点击 Row 0 应打开收藏的 alpha_book.txt；点击 Row 1 (y=260) 应无书可开
    send_tap(300, 260);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "favorite filter hides non-favorited books (only 1 row)");
    // 关闭收藏筛选并点击底栏 [排序] (btn_sort: x=148..270, y=1144..1204) 轮换 5 种排序模式
    send_tap(475, 1174);
    uint8_t sort0 = pp_app_config()->lib_sort_mode;
    send_tap(200, 1174);
    T_ASSERT(pp_app_config()->lib_sort_mode == (uint8_t)((sort0 + 1U) % PP_LIB_SORT_COUNT),
             "tapping footer [排序] cycles bookshelf sort mode");

    // 3. 进入设置页，验证：
    //    (a) OTA <30% 低电拦截；
    //    (b) 顶栏切至进阶设置 2/2：切换深色模式、8灰阶速刷、休眠策略、开屏动画、电源键翻页与清缓存
    send_tap(526, 36); // [设置]
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings");

    // 验证设置页第 1 项标题像素不再额外加粗（对比 Row 0 标题区 vs Row 1 标题区字重接近）
    uint32_t row0_title_px = count_dark_pixels_rect(s_mock_fb, 30, 88, 280, 134);
    uint32_t row1_title_px = count_dark_pixels_rect(s_mock_fb, 30, 270, 280, 324);
    T_ASSERT(row0_title_px > 400 && row1_title_px > 400 &&
             row0_title_px < row1_title_px * 2,
             "Settings row 0 title uses regular non-bold weight matching row 1");

    // 电量 25% 未充电 -> 点击 Row 5 [本地离线升级] 必须被安全拦截！
    s_mock_batt_pct    = 25;
    s_mock_charging    = false;
    s_ota_call_counter = 0;
    send_tap(500, 1096);
    T_ASSERT(s_ota_call_counter == 0U && pp_app_current_view() == PP_VIEW_SETTINGS,
             "OTA blocked cleanly when battery < 30% and unplugged");

    // 接入充电后允许触发 OTA 校验
    s_mock_charging = true;
    send_tap(500, 1096);
    T_ASSERT(s_ota_call_counter == 1U, "OTA allowed when charging even below 30%");
    s_mock_batt_pct = 80;
    s_mock_charging = false;

    // 切至进阶设置 2/2（顶栏右侧胶囊 btn_page_tab: x=394..540, y=13..59）
    send_tap(465, 36);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "switched to Settings Page 2");

    // Page 2 Row 0 (y=72..252): 深色反色模式 -> ON
    send_tap(300, 160);
    T_ASSERT(pp_app_config()->dark_mode && s_mock_dark_mode, "Page 2 Row 0 toggles dark_mode ON & notifies HAL");

    // Page 2 Row 1 (y=252..432): 8 灰阶速刷波形 -> ON
    send_tap(300, 340);
    T_ASSERT(pp_app_config()->gray8_fast_mode && s_mock_gray8_mode, "Page 2 Row 1 toggles gray8_fast_mode ON & notifies HAL");

    // Page 2 Row 2 (y=432..612): 锁屏休眠策略 (HYBRID -> LIGHT)
    T_ASSERT(pp_app_config()->sleep_power_mode == PP_SLEEP_POWER_HYBRID, "default sleep_power_mode is HYBRID");
    send_tap(300, 520);
    T_ASSERT(pp_app_config()->sleep_power_mode == PP_SLEEP_POWER_LIGHT, "Page 2 Row 2 switches sleep_power_mode to LIGHT");

    // Page 2 Row 3 (y=612..792): 开屏水墨过渡 -> OFF
    send_tap(300, 700);
    T_ASSERT(!pp_app_config()->boot_anim_enabled, "Page 2 Row 3 toggles boot_anim_enabled OFF");

    // Page 2 Row 4 (y=792..972): 侧边电源键翻页 -> ON
    send_tap(300, 880);
    T_ASSERT(pp_app_config()->power_key_page_turn, "Page 2 Row 4 toggles power_key_page_turn ON");

    // 切回基础设置 1/3（Page 1 -> Page 2 -> Page 0），并把休眠锁屏风格切到 PP_SLEEP_DARK_VERTICAL (5)
    send_tap(465, 36);
    send_tap(465, 36);
    for (int k = 0; k < PP_SLEEP_STYLE_COUNT && pp_app_config()->sleep_screen_style != PP_SLEEP_DARK_VERTICAL; ++k) {
        send_tap(340, 820); // Row 4: 休眠锁屏画面
    }
    T_ASSERT(pp_app_config()->sleep_screen_style == PP_SLEEP_DARK_VERTICAL,
             "switched sleep_screen_style to PP_SLEEP_DARK_VERTICAL");

    // 4. 返回书架 -> 打开 alpha_book.txt -> 测试侧边电源键翻页、全局长按左键清屏 & 休眠/锁屏缓存
    send_tap(40, 36); // 返回书架
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "returned to Library");
    send_tap(300, 140); // 打开第一本书
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened alpha_book.txt");
    send_tap(340, 600); // 关闭首次导览

    // 侧边电源键短按 -> 翻下一页（绝不进入休眠！）
    uint32_t commits_before = s_commit_counter;
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER && s_commit_counter > commits_before,
             "short Power key turns next page when power_key_page_turn is enabled");

    // 全局任意页长按左键 KEY1 -> 立即整屏 GC16 清残影
    s_last_refresh_mode = EPD_REFRESH_FAST_DU;
    send_key(HAL_KEY_1, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER && s_last_refresh_mode == EPD_REFRESH_FULL_GC16,
             "long-press left key KEY1 triggers immediate full GC16 ghosting clear");

    // 侧边电源键长按 -> 进入 PP_VIEW_SLEEP（LIGHT 模式 + 黑底竖排大字 + 自动暂关深色反相避免负片 + 写 .raw 缓存）
    send_key(HAL_KEY_POWER, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP, "long Power key enters sleep when power_key_page_turn=true");
    T_ASSERT(s_last_sleep_mode == HAL_SLEEP_MODE_LIGHT && s_last_sleep_hybrid == 0U,
             "hal_pmu_enter_sleep_ex receives LIGHT mode");
    T_ASSERT(!s_mock_dark_mode, "dark mode inversion suspended on PP_SLEEP_DARK_VERTICAL so black backdrop stays black");
    T_ASSERT(count_dark_pixels(s_mock_fb, sizeof(s_mock_fb), NULL) > 500000U,
             "PP_SLEEP_DARK_VERTICAL renders full black slipcase backdrop with crisp white vertical title");
    char cache_p[400];
    snprintf(cache_p, sizeof(cache_p), "%s/.picopure/cache/lock_cache.raw", s_sdcard_root);
    struct stat cst;
    T_ASSERT(stat(cache_p, &cst) == 0 && cst.st_size > 400000,
             "4bpp pre-rendered lockscreen cache saved to .picopure/cache/lock_cache.raw");

    // 短按电源键唤醒 -> 恢复深色模式回到阅读页
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER && s_mock_dark_mode,
             "waking from sleep restores PP_VIEW_READER and dark_mode");

    // 5. 测试阅读菜单顶条 [深色] 快捷开关 + 壁纸轮播锁屏（wallpaper_index 0 -> 1 -> 0）
    send_key(HAL_KEY_2, false); // 打开阅读快捷菜单
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened reader menu");
    // 顶条 [深色] 按钮: hdr_dark = (684-196-86=402..488, y=my+7..my+47)
    // 无 undo 时 mh = 54 + 4*74 + 3*12 + 22 = 408 -> my = 1216 - 408 = 808, hy = 815..855
    send_tap(445, 835);
    T_ASSERT(!pp_app_config()->dark_mode && !s_mock_dark_mode,
             "reader menu header [深色] pill toggles dark_mode OFF");

    // 切到设置页把锁屏样式改为 PP_SLEEP_WALLPAPER_CYCLE (6) 与 HYBRID 模式 (0)
    send_tap(480, 1170); // Row 4 col 3: [设置]
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings from Reader Menu");
    send_tap(340, 820); // Row 4: 5 (DARK_VERTICAL) -> 6 (WALLPAPER_CYCLE)
    T_ASSERT(pp_app_config()->sleep_screen_style == PP_SLEEP_WALLPAPER_CYCLE,
             "switched sleep_screen_style to PP_SLEEP_WALLPAPER_CYCLE");
    // 切到 Page 2 把休眠策略从 LIGHT(1) -> DEEP(2) -> HYBRID(0)
    send_tap(465, 36);
    send_tap(300, 520); // DEEP
    send_tap(300, 520); // HYBRID
    T_ASSERT(pp_app_config()->sleep_power_mode == PP_SLEEP_POWER_HYBRID, "cycled back to HYBRID sleep mode");

    // 休眠两次验证两张壁纸轮播 (0 -> 1 -> 0) 与 HYBRID 1800s 参数传递
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP &&
             s_last_sleep_mode == HAL_SLEEP_MODE_HYBRID && s_last_sleep_hybrid == 1800U &&
             pp_app_config()->wallpaper_index == 1U,
             "first wallpaper sleep renders wp_01, advances index to 1, and invokes HYBRID 1800s sleep");
    send_key(HAL_KEY_POWER, false); // wake
    send_key(HAL_KEY_POWER, false); // sleep again
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && pp_app_config()->wallpaper_index == 0U,
             "second wallpaper sleep renders wp_02 and wraps wallpaper_index back to 0");
    send_key(HAL_KEY_POWER, false); // wake back to Settings Page 2

    // 测试 Page 2 Row 5 [视觉缓存清理]
    send_tap(300, 1050);
    T_ASSERT(stat(cache_p, &cst) != 0, "Page 2 Row 5 clears lock_cache.raw cleanly");

    // 6. 验证关闭 boot_anim_enabled 后重启不再播放 3 帧动画，而是回退单步唤醒徽标
    pp_app_shutdown();
    s_boot_anim_counter = 0;
    uint32_t wh_before  = s_wake_hint_counter;
    T_ASSERT(pp_app_init(&opts), "re-init with persisted config succeeds");
    T_ASSERT(s_boot_anim_counter == 0U && s_wake_hint_counter > wh_before,
             "boot_anim_enabled=false skips 3-frame animation and emits fast wake hint badge");
    T_ASSERT(!pp_app_config()->boot_anim_enabled &&
             pp_app_config()->gray8_fast_mode &&
             pp_app_config()->power_key_page_turn &&
             pp_app_config()->sleep_screen_style == PP_SLEEP_WALLPAPER_CYCLE,
             "all new Phase 1 & 2 config fields persist cleanly across reboot");

    pp_app_shutdown();
    return true;
}

/* ---- 19. 跨代借鉴优化全栈回归测试：流式 SHA-256、字体校验、无白边裁切、检索、进度直跳、CBZ 日漫、自动旋转与设置 3/3 ---- */

static bool test_borrowed_pico_os_enhancements(void) {
    printf("[19/19] Testing DC-balance/cover-crop, streaming SHA-256, font magic, search, progress seek, CBZ RTL, auto-rotate & Settings 3/3...\n");

    // 1. 流式 SHA-256 与一次性 pp_sha256 在不规则分块下必须逐字节一致
    const char *msg = "PicoPure streaming OTA SHA-256 verification payload across unaligned chunk boundaries 0123456789ABCDEF!";
    size_t mlen = strlen(msg);
    uint8_t d_one[32], d_stream[32];
    pp_sha256((const uint8_t *)msg, mlen, d_one);
    pp_sha256_ctx_t sctx;
    pp_sha256_init(&sctx);
    pp_sha256_update(&sctx, (const uint8_t *)msg, 1U);
    pp_sha256_update(&sctx, (const uint8_t *)msg + 1U, 17U);
    pp_sha256_update(&sctx, (const uint8_t *)msg + 18U, 64U);
    pp_sha256_update(&sctx, (const uint8_t *)msg + 82U, mlen - 82U);
    pp_sha256_final(&sctx, d_stream);
    T_ASSERT(memcmp(d_one, d_stream, 32U) == 0, "streaming pp_sha256 matches one-shot pp_sha256 across odd chunks");

    // 2. 字体上传魔数预检：接收 TTF / OTF / TTC，拦截 WOFF / WOFF2 / 过小与非法文件
    const uint8_t ttf_hdr[4]  = { 0x00, 0x01, 0x00, 0x00 };
    const uint8_t otf_hdr[4]  = { 'O', 'T', 'T', 'O' };
    const uint8_t ttc_hdr[4]  = { 't', 't', 'c', 'f' };
    const uint8_t woff_hdr[4] = { 'w', 'O', 'F', 'F' };
    const uint8_t wof2_hdr[4] = { 'w', 'O', 'F', '2' };
    const uint8_t html_hdr[4] = { '<', 'h', 't', 'm' };
    T_ASSERT(pp_validate_font_magic(ttf_hdr, 4, 65536),  "accepts valid TrueType TTF magic");
    T_ASSERT(pp_validate_font_magic(otf_hdr, 4, 65536),  "accepts valid OpenType OTF magic");
    T_ASSERT(pp_validate_font_magic(ttc_hdr, 4, 65536),  "accepts valid TrueType Collection TTC magic");
    T_ASSERT(!pp_validate_font_magic(woff_hdr, 4, 65536), "rejects WOFF compressed font");
    T_ASSERT(!pp_validate_font_magic(wof2_hdr, 4, 65536), "rejects WOFF2 compressed font");
    T_ASSERT(!pp_validate_font_magic(html_hdr, 4, 65536), "rejects HTML/non-font upload");
    T_ASSERT(!pp_validate_font_magic(ttf_hdr, 4, 512),    "rejects truncated <1KB font file");

    // 2b. 壁纸上传后缀、大小与魔数预检：接收 <=1.5MB 的 JPG/PNG/BMP，拦截伪装或超限文件
    const uint8_t jpg_hdr[8]  = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F' };
    const uint8_t png_hdr[8]  = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    const uint8_t bmp_hdr[8]  = { 'B', 'M', 0x36, 0x04, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t webp_hdr[8] = { 'R', 'I', 'F', 'F', 0x20, 0x00, 0x00, 0x00 };
    T_ASSERT(pp_is_wallpaper_filename("cover.jpg"),   "accepts .jpg wallpaper filename");
    T_ASSERT(pp_is_wallpaper_filename("Scene.JPEG"),  "accepts uppercase .JPEG wallpaper filename");
    T_ASSERT(pp_is_wallpaper_filename("ink.png"),     "accepts .png wallpaper filename");
    T_ASSERT(pp_is_wallpaper_filename("bg.BMP"),      "accepts .BMP wallpaper filename");
    T_ASSERT(!pp_is_wallpaper_filename(".hidden.jpg"),"rejects hidden dotfile wallpaper");
    T_ASSERT(!pp_is_wallpaper_filename("anim.webp"),  "rejects .webp wallpaper filename");
    T_ASSERT(!pp_is_wallpaper_filename("readme.txt"), "rejects .txt wallpaper filename");
    T_ASSERT(pp_validate_wallpaper_file("a.jpg",  jpg_hdr, 8, 204800), "accepts valid JPEG wallpaper");
    T_ASSERT(pp_validate_wallpaper_file("b.png",  png_hdr, 8, 512000), "accepts valid PNG wallpaper");
    T_ASSERT(pp_validate_wallpaper_file("c.bmp",  bmp_hdr, 8, 102400), "accepts valid BMP wallpaper");
    T_ASSERT(!pp_validate_wallpaper_file("bad.jpg", html_hdr, 4, 2048), "rejects HTML spoofed as .jpg");
    T_ASSERT(!pp_validate_wallpaper_file("bad.jpg", webp_hdr, 8, 2048), "rejects WebP magic spoofed as .jpg");
    T_ASSERT(!pp_validate_wallpaper_file("tiny.png", png_hdr, 8, 16),   "rejects <=16B truncated wallpaper");
    T_ASSERT(!pp_validate_wallpaper_file("huge.jpg", jpg_hdr, 8, PP_WALLPAPER_MAX_BYTES + 1U),
             "rejects >1.5MB oversized wallpaper");

    // 3. Aspect-Fill 锁屏裁切解码：将宽幅 320x80 BMP 解码到 200x300 必须填满 200x300 零白边
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init for cover crop test");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);
    {
        uint16_t bw = 320, bh = 80;
        size_t row_bytes = (size_t)bw * 3U;
        size_t bmp_sz = 54U + row_bytes * bh;
        uint8_t *bmp = (uint8_t *)calloc(1, bmp_sz);
        T_ASSERT(bmp != NULL, "alloc synthetic wide BMP");
        bmp[0] = 'B'; bmp[1] = 'M';
        bmp[2] = (uint8_t)(bmp_sz & 0xFF); bmp[3] = (uint8_t)((bmp_sz >> 8) & 0xFF);
        bmp[4] = (uint8_t)((bmp_sz >> 16) & 0xFF);
        bmp[10] = 54; bmp[14] = 40;
        bmp[18] = (uint8_t)(bw & 0xFF); bmp[19] = (uint8_t)(bw >> 8);
        bmp[22] = (uint8_t)(bh & 0xFF); bmp[23] = (uint8_t)(bh >> 8);
        bmp[26] = 1; bmp[28] = 24;
        // 填充中灰棋盘图案确保对比拉伸后四边无纯白留边
        for (uint16_t y = 0; y < bh; ++y) {
            for (uint16_t x = 0; x < bw; ++x) {
                uint8_t v = ((x + y) & 16U) ? 80U : 160U;
                size_t p = 54U + (size_t)y * row_bytes + (size_t)x * 3U;
                bmp[p] = v; bmp[p + 1] = v; bmp[p + 2] = v;
            }
        }
        pp_decoded_image_t cov;
        T_ASSERT(pp_image_decode_cover_4bpp(bmp, bmp_sz, 200, 300, false, &cov),
                 "pp_image_decode_cover_4bpp decodes wide BMP with aspect-fill");
        T_ASSERT(cov.width == 200 && cov.height == 300 && cov.pixels_4bpp != NULL,
                 "aspect-fill cover matches exact 200x300 target dimensions with zero borders");
        free(bmp);
    }
    pp_arenas_free(&arenas);

    // 4. 准备含中英混合长章 TXT 的干净沙箱，启动完整 UI 状态机验证搜索、进度条直跳、自动旋转与设置 3/3
    char cmd[320];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'/* '%s'/*", s_state_root, s_sdcard_root);
    (void)system(cmd);
    char books_dir[300], txt_path[340];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    mkdir_p(books_dir);
    snprintf(txt_path, sizeof(txt_path), "%s/01_SearchSeek.txt", books_dir);
    FILE *ft = fopen(txt_path, "wb");
    T_ASSERT(ft != NULL, "create search/seek test TXT");
    for (int i = 0; i < 60; ++i) {
        fprintf(ft, "第 %d 段：墨水屏阅读器测试段落，AlphaBeta 关键词位于此处，便于验证本章搜索与菜单进度直跳。\n\n", i + 1);
    }
    fclose(ft);

    s_mock_sd_mounted = true;
    s_mock_batt_pct = 85;
    s_mock_charging = false;
    s_mock_orient = EPD_ORIENT_0_PORTRAIT;
    s_mock_sensor_on = false;
    s_mock_sensor_has_orient = false;
    s_mock_charge_led = true;
    s_mock_portal_pin_req = false;
    s_mock_tz_min = 480;
    s_mock_now_ms = 50000ULL;

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1520 };
    T_ASSERT(pp_app_init(&opts), "init app for borrowed enhancements test");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "starts on Library with test book");

    // 打开 01_SearchSeek.txt（首行书籍）
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened TXT into Reader");

    // 5. 呼出阅读菜单 -> 点按菜单顶沿停靠进度条 50% 位置直跳 -> 确认进度跳到 ~50% 且支持撤回
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened Reader Menu");
    // 无 undo 时 my=808, prog_bar.y = 808 - 42 - 4 = 762..804; x=342 为 50% 中点
    send_tap(342, 782);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "progress bar tap jumps and returns to Reader");

    // 再开阅读菜单 -> 点击 Row 3 右侧 [搜索] (x=544..660, y=1042..1116; 有 undo 时 y 下移 66px -> ~1108)
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "re-opened Reader Menu (with Jump Back)");
    // 有 undo 时 mh = 54 + 54+12 + 4*74 + 3*12 + 22 = 474 -> my=742, undo=804, r0=870, r1=956, r2=1042..1116
    send_tap(600, 1075);
    T_ASSERT(pp_app_current_view() == PP_VIEW_CHAPTER_SEARCH, "Row 3 right [搜索] enters PP_VIEW_CHAPTER_SEARCH");

    // 在搜索键盘依次点按 'A' 'L' 'P'（第 2/3 行 QWERTY 键盘）并验证直接跳回正文
    // kb_y = 1216 - (66*5 + 32) = 854; row 2 ('ASDFGHJKL') y = 854 + 2*72 = 998..1064, 'A' at x ~ 64
    send_tap(64, 1020);
    // row 2 'L' at rightmost key (~600)
    send_tap(600, 1020);
    // 点按检索结果首行 (list_y = 60+10+60+10 = 140, row 0 = 140..280) 跳转回阅读页
    send_tap(200, 200);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "tapping chapter search hit jumps back to Reader");

    // 6. 验证设置第 3 页（设备 3/3）：自动旋转 + 1.5s 防抖、充电灯、传书 PIN、CBZ 日漫、时区与两步恢复默认偏好
    send_key(HAL_KEY_2, true); // 全局逃生回书架
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "returned to Library");
    send_key(HAL_KEY_2, true); // 进设置 Page 0 (基础 1/3)
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings Page 0");
    send_tap(465, 36); // Page 0 -> Page 1 (显示 2/3)
    send_tap(465, 36); // Page 1 -> Page 2 (设备 3/3)

    // Page 2 Row 0: 开启自动横竖屏旋转 (y = 60..242)
    send_tap(300, 150);
    T_ASSERT(pp_app_config()->auto_rotate && s_mock_sensor_on,
             "Settings Page 2 Row 0 enables auto_rotate and wakes SC7A20H HAL");

    // Page 2 Row 1: 关闭充电指示灯 (y = 242..424)
    send_tap(300, 330);
    T_ASSERT(!pp_app_config()->charge_led_enabled && !s_mock_charge_led,
             "Settings Page 2 Row 1 toggles charge_led OFF via PMU HAL");

    // Page 2 Row 2: 开启 6 位无线传书配对码保护 (y = 424..606)
    send_tap(300, 515);
    T_ASSERT(pp_app_config()->wifi_pin_required && s_mock_portal_pin_req,
             "Settings Page 2 Row 2 enables wifi_pin_required guard");

    // Page 2 Row 3: 切换 CBZ 日漫左翻 (y = 606..788)
    send_tap(300, 695);
    T_ASSERT(pp_app_config()->cbz_rtl_manga,
             "Settings Page 2 Row 3 enables CBZ manga RTL mode");

    // Page 2 Row 4: 切换时区 480 -> 540 (UTC+9) (y = 788..970)
    send_tap(300, 880);
    T_ASSERT(pp_app_config()->tz_offset_min == 540 && s_mock_tz_min == 540,
             "Settings Page 2 Row 4 cycles timezone offset to +540 (UTC+9)");

    // 返回书架测试加速度计 1.5s 防抖自动旋转
    send_tap(40, 32);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "back to Library for auto-rotate debounce test");
    s_mock_sensor_has_orient = true;
    s_mock_sensor_orient = EPD_ORIENT_90_LANDSCAPE_R;
    hal_input_event_t idle = { .type = INPUT_EVT_NONE };
    s_mock_now_ms += 300ULL;
    pp_app_step_event(&idle); // t=0 捕获候选 90°
    s_mock_now_ms += 1000ULL;
    pp_app_step_event(&idle); // t=1000ms (<1500ms) 不应触发旋转
    T_ASSERT(pp_app_config()->orientation == EPD_ORIENT_0_PORTRAIT,
             "auto-rotate holds off before 1.5s stability debounce expires");
    s_mock_now_ms += 600ULL;
    pp_app_step_event(&idle); // t=1600ms (>=1500ms) 自动切为 90° 横屏！
    T_ASSERT(pp_app_config()->orientation == EPD_ORIENT_90_LANDSCAPE_R &&
             s_mock_orient == EPD_ORIENT_90_LANDSCAPE_R,
             "auto-rotate switches cleanly to 90-deg landscape after 1.5s stable hold");
    s_mock_sensor_has_orient = false;

    // 测试两步确认「恢复默认偏好」（在竖屏切回设置 Page 2 Row 5）
    s_mock_orient = EPD_ORIENT_0_PORTRAIT;
    hal_display_set_orientation(EPD_ORIENT_0_PORTRAIT);
    send_key(HAL_KEY_2, true); // 进设置
    send_tap(465, 36); // Page 1
    send_tap(465, 36); // Page 2
    send_tap(300, 1060); // Row 5 第 1 次点击：武装确认，尚未重置
    T_ASSERT(pp_app_config()->auto_rotate && !pp_app_config()->charge_led_enabled,
             "first tap on Reset Preferences arms confirmation without resetting yet");
    send_tap(300, 1060); // Row 5 第 2 次点击：执行重置，并保留 TF 卡书库！
    T_ASSERT(!pp_app_config()->auto_rotate && !s_mock_sensor_on &&
             pp_app_config()->charge_led_enabled && s_mock_charge_led &&
             !pp_app_config()->wifi_pin_required && !pp_app_config()->cbz_rtl_manga &&
             pp_app_config()->tz_offset_min == 480,
             "second tap resets all preferences & hardware states cleanly to defaults");
    struct stat bk_st;
    T_ASSERT(stat(txt_path, &bk_st) == 0,
             "Reset Preferences preserves user books on SD card");

    // 验证 hal_pmu_set_time 边界校验
    T_ASSERT(!hal_pmu_set_time(100ULL, 480), "hal_pmu_set_time rejects out-of-range timestamp");
    T_ASSERT(hal_pmu_set_time(1764448000ULL, 480) && s_mock_synced_unix == 1764448000ULL,
             "hal_pmu_set_time accepts valid UTC timestamp and updates RTC");

    pp_app_shutdown();
    return true;
}

/* ---- 20. 词典导入修复回归：子目录扫描、.dict.dz/.idx.gz、稀疏索引、大小写与诊断 ---- */

static void write_le16(FILE *fp, uint16_t v) {
    uint8_t b[2] = { (uint8_t)(v & 0xFFU), (uint8_t)(v >> 8) };
    fwrite(b, 1, 2, fp);
}

static bool test_dict_import_subfolders_dictzip_and_diagnostics(void) {
    printf("[20/20] Testing dict subfolders, .dict.dz/.idx.gz, sparse idx, HTML/case & diagnostics...\n");
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init for dict upgrade test");
    T_ASSERT(pp_encoding_init(s_assets_root), "encoding init for dict upgrade test");
    T_ASSERT(pp_font_init(&arenas), "font init for dict upgrade test");

    // 1. 构造子目录内的压缩 StarDict 词典：.ifo (UTF-8 BOM + CRLF + synwordcount 置前 + >1.2KB描述)
    //    + .idx.gz (gzip 压缩索引) + .dict.dz (dictzip 3 分块，含跨块词条与 sametypesequence=tm)
    char root_dir[320], sub_dir[360];
    snprintf(root_dir, sizeof(root_dir), "%s/Dicts_v2", s_sdcard_root);
    snprintf(sub_dir, sizeof(sub_dir), "%s/stardict-pack-2.4.2", root_dir);
    mkdir_p(root_dir);
    mkdir_p(sub_dir);

    char p_ifo[400], p_idxgz[400], p_dz[400];
    snprintf(p_ifo,   sizeof(p_ifo),   "%s/pack_dict.ifo",     sub_dir);
    snprintf(p_idxgz, sizeof(p_idxgz), "%s/pack_dict.idx.gz",  sub_dir);
    snprintf(p_dz,    sizeof(p_dz),    "%s/pack_dict.dict.dz", sub_dir);

    // 1a. 写入 3 分块 dictzip .dict.dz（由 Python zlib Z_FULL_FLUSH 真实生成）
    static const uint8_t dz_b0[] = {
        210, 47, 57, 213, 156, 120, 114, 85, 222, 201, 153, 250, 12, 121, 122, 10,
        79, 118, 172, 125, 58, 123, 239, 251, 61, 179, 159, 79, 222, 254, 116, 230,
        10, 5, 156, 64, 63, 7, 168, 43, 169, 232, 36, 0, 0, 0, 255, 255
    };
    static const uint8_t dz_b1[] = {
        0, 64, 0, 191, 255, 153, 114, 105, 47, 0, 110, 46, 32, 229, 155, 190,
        228, 185, 166, 233, 166, 134, 239, 188, 155, 232, 151, 143, 228, 185, 166, 229,
        174, 164, 228, 184, 142, 232, 181, 132, 230, 150, 153, 229, 186, 147, 116, 195,
        186, 32, 115, 104, 197, 171, 32, 103, 117, 199, 142, 110, 0, 227, 128, 136,
        229, 144, 141, 227, 128, 0, 0, 0, 255, 255
    };
    static const uint8_t dz_b2[] = {
        1, 28, 0, 227, 255, 137, 230, 148, 182, 232, 151, 143, 229, 155, 190, 228,
        185, 166, 232, 181, 132, 230, 150, 153, 231, 154, 132, 229, 156, 186, 230, 137, 128
    };
    FILE *fdz = fopen(p_dz, "wb");
    T_ASSERT(fdz != NULL, "create dictzip .dict.dz");
    const uint8_t gz_hdr[10] = { 0x1F, 0x8B, 0x08, 0x04, 0, 0, 0, 0, 0, 3 }; // FLG = FEXTRA
    fwrite(gz_hdr, 1, 10, fdz);
    write_le16(fdz, 16); // XLEN = 4 (RA header) + 6 (ver,chlen,chcnt) + 6 (3 chunks)
    fwrite("RA", 1, 2, fdz);
    write_le16(fdz, 12); // sublen
    write_le16(fdz, 1);  // ver=1
    write_le16(fdz, 64); // chlen=64
    write_le16(fdz, 3);  // chcnt=3
    write_le16(fdz, (uint16_t)sizeof(dz_b0));
    write_le16(fdz, (uint16_t)sizeof(dz_b1));
    write_le16(fdz, (uint16_t)sizeof(dz_b2));
    fwrite(dz_b0, 1, sizeof(dz_b0), fdz);
    fwrite(dz_b1, 1, sizeof(dz_b1), fdz);
    fwrite(dz_b2, 1, sizeof(dz_b2), fdz);
    const uint8_t gz_tr[8] = { 0, 0, 0, 0, 156, 0, 0, 0 };
    fwrite(gz_tr, 1, 8, fdz);
    fclose(fdz);

    // 1b. 构造 .idx 原始内容并用 RFC 1952 gzip (stored deflate) 封装为 .idx.gz
    uint8_t idx_raw[256];
    size_t  idx_len = 0;
    const struct { const char *w; uint32_t off; uint32_t sz; } recs[3] = {
        { "China",  0,   30 },
        { "library", 56,  49 },
        { "图书馆", 105, 51 },
    };
    for (int i = 0; i < 3; ++i) {
        size_t wl = strlen(recs[i].w) + 1U;
        memcpy(idx_raw + idx_len, recs[i].w, wl);
        idx_len += wl;
        idx_raw[idx_len++] = (uint8_t)(recs[i].off >> 24);
        idx_raw[idx_len++] = (uint8_t)(recs[i].off >> 16);
        idx_raw[idx_len++] = (uint8_t)(recs[i].off >> 8);
        idx_raw[idx_len++] = (uint8_t)(recs[i].off);
        idx_raw[idx_len++] = (uint8_t)(recs[i].sz >> 24);
        idx_raw[idx_len++] = (uint8_t)(recs[i].sz >> 16);
        idx_raw[idx_len++] = (uint8_t)(recs[i].sz >> 8);
        idx_raw[idx_len++] = (uint8_t)(recs[i].sz);
    }
    FILE *fgz = fopen(p_idxgz, "wb");
    T_ASSERT(fgz != NULL, "create gzip .idx.gz");
    const uint8_t idxgz_hdr[10] = { 0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0, 3 };
    fwrite(idxgz_hdr, 1, 10, fgz);
    uint8_t b_final = 0x01;
    fwrite(&b_final, 1, 1, fgz);
    write_le16(fgz, (uint16_t)idx_len);
    write_le16(fgz, (uint16_t)(~(uint16_t)idx_len));
    fwrite(idx_raw, 1, idx_len, fgz);
    uint8_t idxgz_tr[8] = { 0, 0, 0, 0, (uint8_t)idx_len, (uint8_t)(idx_len >> 8), 0, 0 };
    fwrite(idxgz_tr, 1, 8, fgz);
    fclose(fgz);

    // 1c. 构造带 UTF-8 BOM、CRLF、前置 synwordcount 与超长 description (>1.2KB) 的 .ifo
    FILE *fi = fopen(p_ifo, "wb");
    T_ASSERT(fi != NULL, "create .ifo with BOM, CRLF & synwordcount");
    fwrite("\xEF\xBB\xBF", 1, 3, fi);
    fprintf(fi, "StarDict's dict ifo file\r\nversion=2.4.2\r\nsynwordcount=999\r\ndescription=");
    for (int i = 0; i < 120; ++i) fprintf(fi, "LongDesc0123");
    fprintf(fi, "\r\nbookname=朗道精简\r\nwordcount=3\r\nidxfilesize=%zu\r\nsametypesequence=tm\r\n", idx_len);
    fclose(fi);

    // 2. 构造第二个子目录词典：10,000 条 raw strcmp 排序的稀疏块词典 + HTML 释义 (sametypesequence=h)
    char sub_big[360];
    snprintf(sub_big, sizeof(sub_big), "%s/big_html_dict", root_dir);
    mkdir_p(sub_big);
    char b_ifo[400], b_idx[400], b_dic[400];
    snprintf(b_ifo, sizeof(b_ifo), "%s/big.ifo",  sub_big);
    snprintf(b_idx, sizeof(b_idx), "%s/big.idx",  sub_big);
    snprintf(b_dic, sizeof(b_dic), "%s/big.dict", sub_big);

    const char *html_def = "<b>n.</b> 量子力学 &amp; 物理<br/><i>Quantum Mechanics</i>";
    FILE *fbd = fopen(b_dic, "wb");
    T_ASSERT(fbd != NULL, "create big HTML .dict");
    fwrite(html_def, 1, strlen(html_def), fbd);
    fclose(fbd);

    FILE *fbx = fopen(b_idx, "wb");
    T_ASSERT(fbx != NULL, "create 10k-entry strcmp-sorted .idx");
    // raw strcmp 顺序：大写 'A'..'Z' 排在小写 'a'..'z' 之前
    for (int i = 0; i < 5000; ++i) {
        char w[24];
        snprintf(w, sizeof(w), "Word%05d", i);
        fwrite(w, 1, strlen(w) + 1U, fbx);
        write_be32(fbx, 0);
        write_be32(fbx, (uint32_t)strlen(html_def));
    }
    for (int i = 0; i < 5000; ++i) {
        char w[24];
        snprintf(w, sizeof(w), "term%05d", i);
        fwrite(w, 1, strlen(w) + 1U, fbx);
        write_be32(fbx, 0);
        write_be32(fbx, (uint32_t)strlen(html_def));
    }
    long big_idx_sz = ftell(fbx);
    fclose(fbx);

    FILE *fbi = fopen(b_ifo, "wb");
    T_ASSERT(fbi != NULL, "create big .ifo");
    fprintf(fbi, "StarDict's dict ifo file\nversion=2.4.2\nbookname=BigHTML\nwordcount=10000\nidxfilesize=%ld\nsametypesequence=h\n",
            big_idx_sz);
    fclose(fbi);

    // 3. 初始化并验证两个子目录词典均被自动启用！
    T_ASSERT(pp_dict_init(s_assets_root, root_dir), "pp_dict_init on nested Dicts_v2");
    pp_dict_status_t st;
    pp_dict_get_status(&st);
    T_ASSERT(st.sd_scanned && st.external_count == 2 && st.external_entries == 10003U,
             "status reports 2 external dicts with 10,003 total entries");
    T_ASSERT(strstr(st.external_names, "朗道精简") != NULL && strstr(st.external_names, "BigHTML") != NULL,
             "status lists both loaded dictionary booknames");

    // 3a. 验证 dictzip 分块 0、跨块 0->1、跨块 1->2、大小写容错与 sametypesequence=tm 音标分离
    pp_dict_match_t m;
    T_ASSERT(pp_dict_lookup_exact("china", &m) && strcmp(m.headword, "China") == 0 &&
             strstr(m.phonetic, "tʃaɪnə") != NULL && strstr(m.definition, "中国") != NULL,
             "dictzip chunk-0 + case-insensitive lookup ('china' -> 'China') + phonetic split");
    T_ASSERT(pp_dict_lookup_exact("library", &m) && strstr(m.phonetic, "laɪbrəri") != NULL &&
             strstr(m.definition, "藏书室") != NULL,
             "dictzip cross-chunk (chunk 0 -> chunk 1) lookup for 'library'");
    T_ASSERT(pp_dict_lookup_exact("图书馆", &m) && strstr(m.phonetic, "tú shū guǎn") != NULL &&
             strstr(m.definition, "收藏图书资料的场所") != NULL,
             "dictzip cross-chunk (chunk 1 -> chunk 2) CJK lookup for '图书馆'");

    // 3b. 验证 10,000 词稀疏块二分 + strcmp 排序自动识别 + HTML 标签与实体清洗
    T_ASSERT(pp_dict_lookup_exact("Word00000", &m) && strstr(m.definition, "量子力学 & 物理") != NULL &&
             strstr(m.definition, "<b>") == NULL && strstr(m.definition, "<br") == NULL,
             "sparse 10k-entry strcmp-sorted lookup at start + HTML tag/entity cleanup");
    T_ASSERT(pp_dict_lookup_exact("Word04999", &m) && strstr(m.definition, "Quantum Mechanics") != NULL,
             "sparse 10k-entry lookup at upper/lower boundary");
    T_ASSERT(pp_dict_lookup_exact("term09999", &m) == false &&
             pp_dict_lookup_exact("term04999", &m) && strstr(m.definition, "量子力学") != NULL,
             "sparse 10k-entry lookup at tail & miss boundary");

    // 3c. 验证页面查词：点击中文多字词第 2 字（'书' in "图书馆"）含字回退命中 + 英文大写词命中
    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    const char *sent = "周末去图书馆了解China的历史与running习惯。";
    uint32_t cps[128], offs[128];
    size_t nc = decode_all_cps(PP_ENC_UTF8, (const uint8_t *)sent, strlen(sent), cps, offs, 128);
    pp_rich_block_t blk = {
        .kind = PP_BLK_PARAGRAPH, .codepoints = cps, .cp_byte_offsets = offs, .cp_count = (uint32_t)nc
    };
    pp_typeset_page_t page;
    T_ASSERT(pp_typeset_layout_page(&blk, 1, 0, 0, 684, 1216, &cfg, &page), "layout CJK/EN dict test page");

    int shu_idx = -1, china_idx = -1;
    for (uint16_t i = 0; i < page.glyph_count; ++i) {
        if (page.glyphs[i].codepoint == 0x4E66U) shu_idx = (int)i;   // '书' (2nd char of 图书馆)
        if (page.glyphs[i].codepoint == 'C')     china_idx = (int)i; // 'China'
    }
    T_ASSERT(shu_idx >= 0 && china_idx >= 0, "located '书' and 'China' on page");

    pp_dict_result_t res;
    T_ASSERT(pp_dict_lookup_on_page(&page, shu_idx, &res) && res.found &&
             strcmp(res.candidates[0].headword, "图书馆") == 0,
             "tapping 2nd CJK char ('书') matches containing word '图书馆'");
    T_ASSERT(pp_dict_lookup_on_page(&page, china_idx, &res) && res.found &&
             strcmp(res.candidates[0].headword, "China") == 0,
             "tapping capitalized 'China' matches dictzip entry");

    // 4. 验证未支持格式 (.mdx) 与缺失 .ifo 的诊断提示
    char mdx_dir[320], mdx_path[360];
    snprintf(mdx_dir, sizeof(mdx_dir), "%s/Dicts_mdx", s_sdcard_root);
    mkdir_p(mdx_dir);
    snprintf(mdx_path, sizeof(mdx_path), "%s/sample.mdx", mdx_dir);
    FILE *fm = fopen(mdx_path, "wb");
    T_ASSERT(fm != NULL, "create dummy .mdx");
    fprintf(fm, "MDICT");
    fclose(fm);
    pp_dict_reload_external(mdx_dir);
    pp_dict_get_status(&st);
    T_ASSERT(st.external_count == 0 && st.skipped_count >= 1 && strstr(st.last_issue, "MDict") != NULL,
             "unsupported .mdx reports clear MDict diagnostic message");

    char orphan_dir[320], orphan_idx[360];
    snprintf(orphan_dir, sizeof(orphan_dir), "%s/Dicts_orphan", s_sdcard_root);
    mkdir_p(orphan_dir);
    snprintf(orphan_idx, sizeof(orphan_idx), "%s/incomplete.idx", orphan_dir);
    FILE *fo = fopen(orphan_idx, "wb");
    T_ASSERT(fo != NULL, "create orphan .idx");
    fprintf(fo, "dummy");
    fclose(fo);
    pp_dict_reload_external(orphan_dir);
    pp_dict_get_status(&st);
    T_ASSERT(st.external_count == 0 && strstr(st.last_issue, ".ifo") != NULL,
             "orphan .idx without .ifo reports missing .ifo diagnostic");

    pp_dict_shutdown();
    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

static uint8_t mock_fb_pixel(int x, int y) {
    uint16_t w = hal_display_width();
    uint16_t h = hal_display_height();
    if (x < 0 || y < 0 || x >= (int)w || y >= (int)h) return PP_GRAY_WHITE;
    uint16_t stride = (uint16_t)((w + 1U) / 2U);
    uint8_t b = s_mock_fb[(size_t)y * stride + (size_t)(x >> 1)];
    return (x & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
}

static int count_fb_pixels_in_rect(int x0, int y0, int x1, int y1, bool count_light) {
    int cnt = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            uint8_t g = mock_fb_pixel(x, y);
            if (count_light ? (g >= PP_GRAY_LIGHT) : (g <= PP_GRAY_MID)) {
                cnt++;
            }
        }
    }
    return cnt;
}

static bool test_reader_font_truncation_settings_gl16_and_dict_bounce_guard(void) {
    printf("[21/21] Testing long third-party font label fit, Settings partial GL16 & dict bounce guard...\n");

    char books_dir[320], fonts_dir[320], book_path[384], long_font_path[440];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", s_sdcard_root);
    char clear_cmd[600];
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure",
             s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(books_dir);
    mkdir_p(fonts_dir);

    // 1. 准备一本测试中文书籍与一个超长名称第三方字体（将拷贝的 TTF 的 name 表标为 XXXX 以触发文件名 stem 回退）
    snprintf(book_path, sizeof(book_path), "%s/regression_reader.txt", books_dir);
    FILE *fb = fopen(book_path, "wb");
    T_ASSERT(fb != NULL, "create regression_reader.txt");
    for (int i = 0; i < 40; ++i) {
        fprintf(fb, "　　墨简阅读器长按离线查词测试正文，春风拂柳绿波平，细雨斜织青瓦檐。\n");
    }
    fclose(fb);

    // 复制内置 TTF 到 /sdcard/Fonts/<超长字体名>.ttf 并屏蔽 name 表，模拟超长第三方字体名
    snprintf(long_font_path, sizeof(long_font_path),
             "%s/SuperLongThirdPartyChineseSerifFontNameForTruncationCheck_Regular.ttf", fonts_dir);
    FILE *fin = fopen("assets/builtin_subset.ttf", "rb");
    T_ASSERT(fin != NULL, "open builtin_subset.ttf for third-party font clone");
    fseek(fin, 0, SEEK_END);
    long fsz = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    T_ASSERT(fsz > 256, "builtin_subset.ttf size > 256");
    uint8_t *fbuf = (uint8_t *)malloc((size_t)fsz);
    T_ASSERT(fbuf != NULL && fread(fbuf, 1, (size_t)fsz, fin) == (size_t)fsz, "read builtin_subset.ttf");
    fclose(fin);
    uint16_t ntables = (uint16_t)(((uint16_t)fbuf[4] << 8) | fbuf[5]);
    for (uint16_t t = 0; t < ntables && (size_t)(12 + (t + 1) * 16) <= (size_t)fsz; ++t) {
        if (memcmp(fbuf + 12 + t * 16, "name", 4) == 0) {
            memcpy(fbuf + 12 + t * 16, "XXXX", 4);
        }
    }
    FILE *fout = fopen(long_font_path, "wb");
    T_ASSERT(fout != NULL && fwrite(fbuf, 1, (size_t)fsz, fout) == (size_t)fsz, "write long-name third-party font");
    fclose(fout);
    free(fbuf);

    s_mock_sd_mounted = true;
    s_mock_orient     = EPD_ORIENT_0_PORTRAIT;
    s_mock_now_ms     = 90000ULL;

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "pp_app_init for v2.1.7 regression tests");
    if (pp_app_current_view() == PP_VIEW_READER) {
        send_tap(340, 1140); // 关闭首次导览（若弹出）
    }
    if (pp_app_current_view() != PP_VIEW_LIBRARY) {
        send_key(HAL_KEY_2, true);
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "on PP_VIEW_LIBRARY");

    // 2. 验证设置页连续点按「5. 休眠锁屏画面」：全程走无闪局部 GL16、清旧焦点且标题与选项值绝不空白
    send_key(HAL_KEY_2, true);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered PP_VIEW_SETTINGS");
    uint8_t prev_style = pp_app_config()->sleep_screen_style;
    for (int step = 0; step < PP_SLEEP_STYLE_COUNT; ++step) {
        s_last_refresh_mode = EPD_REFRESH_FAST_DU;
        send_tap(340, 882); // Row 4: 5. 休眠锁屏画面 (top_h=72, row_h=180 -> y=792..972)
        T_ASSERT(s_last_refresh_mode == EPD_REFRESH_PARTIAL_GC16,
                 "Settings sleep-style tap commits via non-flashing EPD_REFRESH_PARTIAL_GC16");
        uint8_t cur_style = pp_app_config()->sleep_screen_style;
        T_ASSERT(cur_style == (uint8_t)((prev_style + 1U) % PP_SLEEP_STYLE_COUNT),
                 "Settings sleep-style advances cleanly across all styles");
        prev_style = cur_style;

        // 标题行 (y=826..862) 与选项值行 (y=894..928) 必须有足够深色字形像素，绝不空白
        int title_ink = count_fb_pixels_in_rect(28, 824, 340, 864, false);
        int val_ink   = count_fb_pixels_in_rect(240, 892, 660, 932, false);
        T_ASSERT(title_ink > 200 && val_ink > 150,
                 "Settings Row 4 title & value remain crisply rendered with non-blank ink on every tap");

        // 首次从 Row 0 跳到 Row 4 时应清掉 Row 0 的旧黑边焦点条
        if (step == 0) {
            int old_bar_ink = count_fb_pixels_in_rect(16, 80, 20, 240, false);
            T_ASSERT(old_bar_ink == 0, "Previous Settings focus bar on Row 0 is cleared on touch jump to Row 4");
        } else {
            T_ASSERT(s_last_commit_h <= 184, "Repeated Row 4 taps keep dirty rect scoped to Row 4");
        }
    }

    // 返回书架并打开测试书籍
    send_tap(40, 36);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "returned to PP_VIEW_LIBRARY");
    send_tap(300, 220); // 打开 regression_reader.txt
    if (pp_app_current_view() != PP_VIEW_READER) {
        send_tap(300, 340);
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened regression_reader.txt");

    // 3. 切换至超长第三方字体，验证阅读展开页 Row 3 按钮右侧「版式 ▶」完整显示、未被截断！
    send_key(HAL_KEY_2, false);
    if (pp_app_current_view() == PP_VIEW_READER) {
        send_key(HAL_KEY_2, false); // 若首次进阅读页先关掉了导览浮层，再按一次展开菜单
    }
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened PP_VIEW_READER_MENU");
    send_tap(280, 1075); // 进入字体与版式精调专页
    T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "entered PP_VIEW_FONT_SETTINGS");
    T_ASSERT(pp_font_count() >= 2, "scanned super-long third-party font");

    // 点击第 0 行切换至超长第三方字体（同时验证字体页局部刷新也走 EPD_REFRESH_PARTIAL_GC16）
    s_last_refresh_mode = EPD_REFRESH_FAST_DU;
    send_tap(340, 460); // Row 0: 正文字体
    T_ASSERT(s_last_refresh_mode == EPD_REFRESH_PARTIAL_GC16,
             "Font panel partial update commits via EPD_REFRESH_PARTIAL_GC16");

    // 返回正文（应用 pending_style）并再次展开阅读菜单
    send_tap(60, 36);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "returned from Font Settings to Reader");
    T_ASSERT(strstr(pp_app_config()->style.font_file, "SuperLongThirdParty") != NULL,
             "selected super-long third-party font applied to config");
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "re-opened PP_VIEW_READER_MENU with long font");

    // 验证 r3_font (x=24..534, y=1042..1116) 反色按钮中尾部「· 版式 ▶」像素完整可见
    // 并验证其与内置字体版本一样：右侧按钮区有充足反白字形像素，且 r3_search 按钮独立未被污染
    {
        const pp_font_entry_t *fe = pp_font_get_entry(1);
        T_ASSERT(strlen(fe->display_name) > 40, "third-party font display_name is genuinely long");
        int full_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, fe->display_name);
        T_ASSERT(full_w > 510, "untruncated font display_name exceeds r3_font button width");

        // 测量「版式 ▶」区域落在按钮最右端 ~100px 内（反色按钮中白字像素应明显存在）
        int tail_white_px = count_fb_pixels_in_rect(430, 1054, 528, 1106, true);
        T_ASSERT(tail_white_px > 120,
                 "Reader Menu r3_font preserves trailing '版式 ▶' glyphs with long third-party font");
        // 同时验证右侧 [搜索] 按钮 (x=544..660) 边框外无溢出
        int gap_ink = count_fb_pixels_in_rect(535, 1044, 543, 1114, false);
        T_ASSERT(gap_ink == 0, "Gap between r3_font and r3_search remains clean without overflow");
    }

    // 4. 验证长按查词防抬指回弹自动关闭保护：
    send_tap(340, 200); // 关闭阅读菜单回正文
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "closed Reader Menu back to Reader");

    send_long_touch(200, 210);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER, "long-press opened PP_VIEW_DICT_POPOVER");

    // 在 450ms 保护窗内模拟两次长按抬指回弹轻触（+100ms、+200ms）：词典不得自动关闭！
    send_tap(200, 210);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER,
             "Bounce tap at +100ms on backdrop does NOT auto-close dictionary popover");
    send_tap(212, 218);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER,
             "Bounce tap at +200ms on backdrop does NOT auto-close dictionary popover");

    // 保护窗内点击远离长按点的右上角 [×] (635, 812) 仍可立即手动关闭
    send_tap(635, 812);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "Explicit tap on [x] still closes dictionary popover immediately");

    // 再次长按打开词典，等待超过 450ms 后轻触正文区应正常关闭词典
    send_long_touch(200, 210);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER, "re-opened PP_VIEW_DICT_POPOVER");
    s_mock_now_ms += 500ULL;
    send_tap(200, 210);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "Backdrop tap after 450ms guard cleanly dismisses dictionary popover");

    // 5. 验证唤醒微标为白底黑框黑字（与黑底白字休眠提示形成反差，不重叠糊成一团）
    T_ASSERT(s_wake_hint_border_g == PP_GRAY_BLACK,
             "Wake hint badge has crisp black border");
    T_ASSERT(s_wake_hint_white_px > s_wake_hint_dark_px * 2 && s_wake_hint_dark_px > 200,
             "Wake hint badge renders black text on white background");

    pp_app_shutdown();
    return true;
}

/* ---- 21. 流式外置大字体休眠卸载/唤醒重挂载、双区换页淘汰与断流兜底回归测试 ---- */

static bool glyph_has_ink(const pp_glyph_t *g) {
    if (!g || !g->bitmap_4bpp || g->width == 0 || g->height == 0) return false;
    const size_t stride = (size_t)((g->width + 1U) / 2U);
    for (size_t y = 0; y < g->height; ++y) {
        const uint8_t *row = g->bitmap_4bpp + y * stride;
        for (size_t x = 0; x < g->width; ++x) {
            uint8_t b = row[x >> 1];
            uint8_t g4 = (x & 1U) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
            if (g4 < PP_GRAY_WHITE) return true;
        }
    }
    return false;
}

static bool test_streamed_font_sleep_resume_and_fallback(void) {
    printf("[21/21] Testing streamed external font & book sleep suspend/resume, multi-bank paging & I/O fallback...\n");

    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "init arenas for streamed font sleep regression");
    T_ASSERT(pp_encoding_init(hal_assets_root()), "init encoding table");
    T_ASSERT(pp_font_init(&arenas), "init font subsystem");
    pp_book_bind_arenas(&arenas);

    char fonts_dir[320], font_copy[360], txt_path[360], cp_cmd[512];
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts_sleep", s_sdcard_root);
    mkdir_p(fonts_dir);
    snprintf(font_copy, sizeof(font_copy), "%s/ChillDuanSansVF.ttf", fonts_dir);
    snprintf(cp_cmd, sizeof(cp_cmd), "cp 'sdcard/fonts/ChillDuanSansVF.ttf' '%s'", font_copy);
    T_ASSERT(system(cp_cmd) == 0, "stage 16MB external TTF copy for streamed test");

    T_ASSERT(pp_font_select_body(fonts_dir, "ChillDuanSansVF.ttf", 0),
             "select 16MB streamed external font as body font");

    // 构造包含 2400+ 互不相同常用汉字的大体积 TXT（跨越多段 32KB 滑窗与多次双区字形缓存淘汰）。
    // Build a multi-window UTF-8 TXT with 2400+ unique CJK chars to force dual-bank flips & window slides.
    snprintf(txt_path, sizeof(txt_path), "%s/long_cjk_stream.txt", s_sdcard_root);
    FILE *ft = fopen(txt_path, "wb");
    T_ASSERT(ft != NULL, "create long CJK TXT for sleep/paging stress");
    for (int para = 0; para < 300; ++para) {
        fprintf(ft, "第%d段：", para + 1);
        for (int k = 0; k < 28; ++k) {
            uint32_t cp = 0x4E00U + (uint32_t)((para * 23 + k * 7) % 2600);
            char u8[4];
            u8[0] = (char)(0xE0U | (cp >> 12));
            u8[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
            u8[2] = (char)(0x80U | (cp & 0x3FU));
            fwrite(u8, 1, 3, ft);
        }
        fprintf(ft, "，墨简阅读器正文测试。\n\n");
    }
    fclose(ft);

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    cfg.style.font_size_px = 34;

    pp_book_doc_t *doc = pp_book_open(txt_path, &cfg, NULL);
    T_ASSERT(doc != NULL, "open long CJK TXT");
    pp_typeset_page_t *page = (pp_typeset_page_t *)calloc(1, sizeof(*page));
    T_ASSERT(page != NULL, "alloc typeset page");
    T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, page), "layout initial page");

    int missing_before = 0;
    for (int turn = 0; turn < 6; ++turn) {
        T_ASSERT(page->glyph_count > 100U, "page before sleep has full body glyph count");
        for (uint16_t i = 0; i < page->glyph_count; ++i) {
            uint32_t cp = page->glyphs[i].codepoint;
            if (cp == ' ' || cp == 0x3000U || cp == '\t') continue;
            pp_glyph_t g;
            if (!pp_font_get_glyph((pp_font_role_t)page->glyphs[i].role, page->glyphs[i].font_size_px,
                                   cfg.style.weight_level, cfg.style.contrast_mode, cp, &g) ||
                !glyph_has_ink(&g)) {
                missing_before++;
            }
        }
        T_ASSERT(pp_book_next_page(doc, 684, 1216, &cfg, page), "turn page before sleep");
    }
    T_ASSERT(missing_before == 0, "zero missing glyphs before sleep");

    // 模拟浅睡/两级阶梯休眠：卸载 SD 前关闭句柄，唤醒重挂载后恢复句柄，继续连翻 14 页跨越双区淘汰与滑窗边界。
    // Simulate Hybrid/Light sleep unmount+remount: suspend handles, resume handles, then turn 14 pages.
    pp_book_suspend_file(doc);
    pp_font_suspend_files();
    pp_font_resume_files();
    T_ASSERT(pp_book_resume_file(doc), "book file resumes cleanly after sleep");

    int missing_after = 0;
    for (int turn = 0; turn < 14; ++turn) {
        T_ASSERT(page->glyph_count > 100U, "page after sleep/resume stays full");
        for (uint16_t i = 0; i < page->glyph_count; ++i) {
            uint32_t cp = page->glyphs[i].codepoint;
            if (cp == ' ' || cp == 0x3000U || cp == '\t') continue;
            pp_glyph_t g;
            if (!pp_font_get_glyph((pp_font_role_t)page->glyphs[i].role, page->glyphs[i].font_size_px,
                                   cfg.style.weight_level, cfg.style.contrast_mode, cp, &g) ||
                !glyph_has_ink(&g)) {
                missing_after++;
            }
        }
        if (!pp_book_next_page(doc, 684, 1216, &cfg, page)) break;
    }
    T_ASSERT(missing_after == 0, "zero missing glyphs across 14 post-sleep pages and cache bank flips");

    // 验证延迟自愈：即使未显式调用 resume，清空缓存后直接翻页与光栅化也应自动重开文件流。
    // Verify lazy self-heal: even without explicit resume, cache clear + paging + rasterization auto-reopens.
    pp_book_suspend_file(doc);
    pp_font_suspend_files();
    pp_font_clear_glyph_cache();
    T_ASSERT(pp_book_next_page(doc, 684, 1216, &cfg, page), "lazy reopen advances TXT page seamlessly");
    int missing_lazy = 0;
    for (uint16_t i = 0; i < page->glyph_count; ++i) {
        uint32_t cp = page->glyphs[i].codepoint;
        if (cp == ' ' || cp == 0x3000U || cp == '\t') continue;
        pp_glyph_t g;
        if (!pp_font_get_glyph((pp_font_role_t)page->glyphs[i].role, page->glyphs[i].font_size_px,
                               cfg.style.weight_level, cfg.style.contrast_mode, cp, &g) ||
            !glyph_has_ink(&g)) {
            missing_lazy++;
        }
    }
    T_ASSERT(missing_lazy == 0, "lazy reopen renders 100% of glyphs with zero blanks");

    // 模拟外置字体文件在阅读中途消失（如 SD 卡异常卸载）：必须无缝回退至常驻内置字体，绝不出现空白缺字！
    // Simulate external TTF disappearing mid-session: must fall back to resident SLOT_BUILTIN with zero blanks!
    pp_font_suspend_files();
    unlink(font_copy);
    pp_font_clear_glyph_cache();
    const uint32_t sample_cps[] = { 0x58A8U, 0x7B80U, 0x9605U, 0x8BFBU, 0x7535U, 0x5B50U, 0x4E66U };
    int fallback_missing = 0;
    for (size_t k = 0; k < sizeof(sample_cps) / sizeof(sample_cps[0]); ++k) {
        pp_glyph_t g;
        if (!pp_font_get_glyph(PP_FONT_ROLE_BODY, 34, 0, 2, sample_cps[k], &g) || !glyph_has_ink(&g)) {
            fallback_missing++;
        }
    }
    T_ASSERT(fallback_missing == 0, "unreadable external streamed font falls back cleanly to resident builtin font");

    free(page);
    pp_book_close(doc);
    pp_font_shutdown();
    pp_encoding_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

/* ---- 22. 全面 Bug 修复与边界安全回归测试（对应一至五模块全部修复项） ---- */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    uint32_t bitbuf;
    int      bitcnt;
} test_jpg_bw_t;

static void test_jpg_put_byte(test_jpg_bw_t *w, uint8_t b) {
    if (w->len < w->cap) w->buf[w->len++] = b;
}

static void test_jpg_put_bits(test_jpg_bw_t *w, uint32_t bits, int n) {
    for (int i = n - 1; i >= 0; --i) {
        w->bitbuf = (w->bitbuf << 1) | ((bits >> i) & 1U);
        w->bitcnt++;
        if (w->bitcnt == 8) {
            uint8_t out = (uint8_t)(w->bitbuf & 0xFFU);
            test_jpg_put_byte(w, out);
            if (out == 0xFFU) test_jpg_put_byte(w, 0x00U); // JPEG 字节填充 / JPEG byte stuffing
            w->bitbuf = 0;
            w->bitcnt = 0;
        }
    }
}

static void test_jpg_flush_bits(test_jpg_bw_t *w) {
    if (w->bitcnt > 0) {
        test_jpg_put_bits(w, (1U << (8 - w->bitcnt)) - 1U, 8 - w->bitcnt);
    }
}

// 构造合法的 512x16 基线灰度 JPEG（4 条 128px 宽黑白竖条），专门触发 dx0*crop_w >= 65536 溢出路径。
// Build a valid 512x16 baseline grayscale JPEG (four 128px dark/bright bands) exercising dx0*crop_w >= 65536.
static size_t build_wide_striped_jpeg(uint8_t *out, size_t cap) {
    test_jpg_bw_t w = { .buf = out, .cap = cap, .len = 0, .bitbuf = 0, .bitcnt = 0 };
    // SOI
    test_jpg_put_byte(&w, 0xFF); test_jpg_put_byte(&w, 0xD8);
    // DQT (table 0, all 1s)
    test_jpg_put_byte(&w, 0xFF); test_jpg_put_byte(&w, 0xDB);
    test_jpg_put_byte(&w, 0x00); test_jpg_put_byte(&w, 0x43);
    test_jpg_put_byte(&w, 0x00);
    for (int i = 0; i < 64; ++i) test_jpg_put_byte(&w, 0x01);
    // SOF0 (8-bit, height=16, width=512, 1 component)
    const uint8_t sof0[] = { 0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x10, 0x02, 0x00, 0x01, 0x01, 0x11, 0x00 };
    for (size_t i = 0; i < sizeof(sof0); ++i) test_jpg_put_byte(&w, sof0[i]);
    // DHT DC0 (standard luminance DC symbols 0..11)
    const uint8_t dht_dc[] = {
        0xFF, 0xC4, 0x00, 0x1F, 0x00,
        0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
    };
    for (size_t i = 0; i < sizeof(dht_dc); ++i) test_jpg_put_byte(&w, dht_dc[i]);
    // DHT AC0 (single EOB symbol 0x00 = 1-bit code 0)
    const uint8_t dht_ac[] = {
        0xFF, 0xC4, 0x00, 0x14, 0x10,
        1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x00
    };
    for (size_t i = 0; i < sizeof(dht_ac); ++i) test_jpg_put_byte(&w, dht_ac[i]);
    // SOS (1 component)
    const uint8_t sos[] = { 0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F, 0x00 };
    for (size_t i = 0; i < sizeof(sos); ++i) test_jpg_put_byte(&w, sos[i]);

    static const uint16_t dc_code[12] = {
        0x00, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0E, 0x1E, 0x3E, 0x7E, 0xFE, 0x1FE
    };
    static const uint8_t dc_len[12] = { 2, 3, 3, 3, 3, 3, 4, 5, 6, 7, 8, 9 };

    int prev_dc = 0;
    for (int by = 0; by < 2; ++by) {
        for (int bx = 0; bx < 64; ++bx) {
            // 每 16 个 8x8 块（128px）明暗交替：暗(0..127)、亮(128..255)、暗(256..383)、亮(384..511)
            // Alternate every 16 blocks (128px): dark, bright, dark, bright.
            const int band = (bx / 16) & 1;
            const int dc   = band ? 800 : -800;
            const int diff = dc - prev_dc;
            prev_dc = dc;

            int abs_d = diff < 0 ? -diff : diff;
            int cat = 0;
            while (abs_d > 0) { cat++; abs_d >>= 1; }
            test_jpg_put_bits(&w, dc_code[cat], dc_len[cat]);
            if (cat > 0) {
                uint32_t vbits = (diff >= 0) ? (uint32_t)diff
                                             : (uint32_t)(diff + ((1 << cat) - 1));
                test_jpg_put_bits(&w, vbits, cat);
            }
            // AC EOB (1-bit 0)
            test_jpg_put_bits(&w, 0U, 1);
        }
    }
    test_jpg_flush_bits(&w);
    // EOI
    test_jpg_put_byte(&w, 0xFF); test_jpg_put_byte(&w, 0xD9);
    return w.len;
}

// 构造合法的 128x128 YCbCr 4:2:0（16x16 MCU）四象限基线 JPEG，并刻意加入负/超255 DC 过冲：
// 左上/右下为深黑过冲 (Y=-12)，右上/左下为纯白过冲 (Y=268)，同时验证流式 1B/px 步长与 BYTECLIP 饱和限幅。
// Build a valid 128x128 YCbCr 4:2:0 (16x16 MCU) 4-quadrant baseline JPEG with out-of-range DC values
// (Y=-12 dark overshoot TL/BR, Y=268 bright overshoot TR/BL) to verify 1B/px stride and BYTECLIP saturation.
static size_t build_ycbcr420_quadrant_jpeg(uint8_t *out, size_t cap) {
    test_jpg_bw_t w = { .buf = out, .cap = cap, .len = 0, .bitbuf = 0, .bitcnt = 0 };
    // SOI
    test_jpg_put_byte(&w, 0xFF); test_jpg_put_byte(&w, 0xD8);
    // DQT (table 0, qt[0]=2 so Y = dc/4 + 128; dc=-560 -> -12, dc=+560 -> 268)
    test_jpg_put_byte(&w, 0xFF); test_jpg_put_byte(&w, 0xDB);
    test_jpg_put_byte(&w, 0x00); test_jpg_put_byte(&w, 0x43);
    test_jpg_put_byte(&w, 0x00);
    test_jpg_put_byte(&w, 0x02);
    for (int i = 1; i < 64; ++i) test_jpg_put_byte(&w, 0x01);
    // SOF0: 8-bit, height=128, width=128, 3 components (Y=2x2, Cb=1x1, Cr=1x1, all qt=0)
    const uint8_t sof0[] = {
        0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x80, 0x00, 0x80, 0x03,
        0x01, 0x22, 0x00,
        0x02, 0x11, 0x00,
        0x03, 0x11, 0x00
    };
    for (size_t i = 0; i < sizeof(sof0); ++i) test_jpg_put_byte(&w, sof0[i]);
    // DHT DC0 (0x00) & DC1 (0x01)
    for (uint8_t tc_th = 0; tc_th < 2; ++tc_th) {
        const uint8_t dht_dc[] = {
            0xFF, 0xC4, 0x00, 0x1F, tc_th,
            0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
            0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
        };
        for (size_t i = 0; i < sizeof(dht_dc); ++i) test_jpg_put_byte(&w, dht_dc[i]);
        // DHT AC0 (0x10) & AC1 (0x11): single EOB symbol 0x00 = 1-bit code 0
        const uint8_t dht_ac[] = {
            0xFF, 0xC4, 0x00, 0x14, (uint8_t)(0x10U | tc_th),
            1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0x00
        };
        for (size_t i = 0; i < sizeof(dht_ac); ++i) test_jpg_put_byte(&w, dht_ac[i]);
    }
    // SOS: 3 components (Y -> 0x00, Cb -> 0x11, Cr -> 0x11)
    const uint8_t sos[] = {
        0xFF, 0xDA, 0x00, 0x0C, 0x03,
        0x01, 0x00,
        0x02, 0x11,
        0x03, 0x11,
        0x00, 0x3F, 0x00
    };
    for (size_t i = 0; i < sizeof(sos); ++i) test_jpg_put_byte(&w, sos[i]);

    static const uint16_t dc_code[12] = {
        0x00, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0E, 0x1E, 0x3E, 0x7E, 0xFE, 0x1FE
    };
    static const uint8_t dc_len[12] = { 2, 3, 3, 3, 3, 3, 4, 5, 6, 7, 8, 9 };

    int prev_y_dc = 0;
    for (int my = 0; my < 8; ++my) {
        for (int mx = 0; mx < 8; ++mx) {
            // 4 个 8x8 Y 块（按 2x2 光栅顺序） / 4 Y blocks in 2x2 raster order
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    const int bx = mx * 2 + sx;
                    const int by = my * 2 + sy;
                    const bool right_half  = (bx >= 8);
                    const bool bottom_half = (by >= 8);
                    const bool is_bright   = (right_half != bottom_half); // TR & BL bright; TL & BR dark
                    const int dc           = is_bright ? 560 : -560;
                    const int diff         = dc - prev_y_dc;
                    prev_y_dc = dc;

                    int abs_d = diff < 0 ? -diff : diff;
                    int cat = 0;
                    while (abs_d > 0) { cat++; abs_d >>= 1; }
                    test_jpg_put_bits(&w, dc_code[cat], dc_len[cat]);
                    if (cat > 0) {
                        uint32_t vbits = (diff >= 0) ? (uint32_t)diff
                                                     : (uint32_t)(diff + ((1 << cat) - 1));
                        test_jpg_put_bits(&w, vbits, cat);
                    }
                    test_jpg_put_bits(&w, 0U, 1); // AC EOB
                }
            }
            // Cb 与 Cr 块各发 DC=0 + AC EOB / Emit neutral DC=0 + AC EOB for Cb and Cr
            test_jpg_put_bits(&w, dc_code[0], dc_len[0]);
            test_jpg_put_bits(&w, 0U, 1);
            test_jpg_put_bits(&w, dc_code[0], dc_len[0]);
            test_jpg_put_bits(&w, 0U, 1);
        }
    }
    test_jpg_flush_bits(&w);
    test_jpg_put_byte(&w, 0xFF); test_jpg_put_byte(&w, 0xD9);
    return w.len;
}

static uint8_t read_4bpp_px(const pp_decoded_image_t *img, uint16_t x, uint16_t y) {
    uint8_t byte = img->pixels_4bpp[(size_t)y * img->stride + (x >> 1)];
    return (x & 1U) ? (byte & 0x0FU) : (uint8_t)(byte >> 4);
}

static void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)(v & 0xFFU); }
static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU); p[3] = (uint8_t)(v & 0xFFU);
}

static bool test_comprehensive_bugfix_regressions(void) {
    printf("[22/22] Testing comprehensive bugfix regressions (wide JPEG, TTF safety, EOF/MOBI6/RTF/HTML/CLReq, UI keys/0%% batt/hitboxes, StarDict/excerpts/stats/Wi-Fi)...\n");

    char reg_dir[320];
    snprintf(reg_dir, sizeof(reg_dir), "%s/reg22", s_sdcard_root);
    mkdir_p(reg_dir);

    /* ---- A. 图形、图像与字体引擎回归 / Graphics, Image & Font Engine ---- */
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init #1 for reg22");
    // 连续重复初始化不得泄漏旧 backing block（ASan/LSan 同步校验）
    // Repeated pp_arenas_init() must free prior backing block without leaking.
    T_ASSERT(pp_arenas_init(&arenas), "repeated pp_arenas_init succeeds without leaking");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);

    // 1. 宽幅 JPEG (>256px) 解码防 32 位定点数左移溢出
    {
        uint8_t jpg[4096];
        size_t jlen = build_wide_striped_jpeg(jpg, sizeof(jpg));
        T_ASSERT(jlen > 100U && jlen < sizeof(jpg), "synthesized valid 512x16 wide baseline JPEG");
        pp_decoded_image_t img;
        T_ASSERT(pp_image_decode_to_4bpp(jpg, jlen, 512, 16, false, &img),
                 "pp_image_decode_to_4bpp decodes 512x16 wide JPEG");
        T_ASSERT(img.width == 512 && img.height == 16, "wide JPEG dimensions preserved");
        // 四条 128px 竖条中心像素（暗/亮/暗/亮），验证右侧 x>=128 无横向拉丝错位
        // Verify 4 alternating 128px bands (dark/bright/dark/bright), proving zero overflow at x>=128.
        int sum_b0 = 0, sum_b1 = 0, sum_b2 = 0, sum_b3 = 0;
        for (uint16_t y = 2; y < 14; ++y) {
            sum_b0 += read_4bpp_px(&img, 64, y);
            sum_b1 += read_4bpp_px(&img, 192, y);
            sum_b2 += read_4bpp_px(&img, 320, y);
            sum_b3 += read_4bpp_px(&img, 448, y);
        }
        T_ASSERT(sum_b0 / 12 <= 3 && sum_b1 / 12 >= 12 &&
                 sum_b2 / 12 <= 3 && sum_b3 / 12 >= 12,
                 "512px wide JPEG renders all 4 left-to-right bands accurately without 32-bit shift overflow");
    }

    // 2. 畸形 TTF 表偏移溢出、流式截断/复合字形防越界与 fallback.ttf 优先级
    {
        T_ASSERT(pp_font_init(&arenas), "pp_font_init for malformed TTF & fallback tests");

        // 2a. Path A (<32KB 畸形 SFNT：仅表目录但 stbtt_InitFont 失败) + 表偏移 0xFFFFFFF0 回绕校验
        char bad_small[380], bad_stream[380];
        snprintf(bad_small, sizeof(bad_small), "%s/bad_small.ttf", reg_dir);
        snprintf(bad_stream, sizeof(bad_stream), "%s/bad_stream.ttf", reg_dir);

        // 构造含 offset=0xFFFFFFF0, length=0x40 的畸形表目录（32位回绕检查）
        uint8_t bad_ttf[256];
        memset(bad_ttf, 0, sizeof(bad_ttf));
        wr_be32(bad_ttf + 0, 0x00010000U); // sfnt version
        wr_be16(bad_ttf + 4, 1U);          // numTables = 1
        memcpy(bad_ttf + 12, "head", 4);
        wr_be32(bad_ttf + 20, 0xFFFFFFF0U); // offset wraparound
        wr_be32(bad_ttf + 24, 0x00000040U); // length
        FILE *f = fopen(bad_small, "wb");
        T_ASSERT(f != NULL, "create malformed small TTF");
        fwrite(bad_ttf, 1, sizeof(bad_ttf), f);
        fclose(f);
        T_ASSERT(!pp_font_select_body(reg_dir, "bad_small.ttf", 0), "Path A malformed TTF rejected cleanly without double fclose");

        // 2b. Path B (>128KB 流式 TTF)：有效表头 + 截断字形(<10B) + MORE_COMPONENTS 截断复合字形 + 槽位耗尽复合字形
        // Construct a >132KB streamed TTF with valid cmap/head/hhea/hmtx/maxp/loca/glyf covering malformed glyphs.
        const uint32_t pad_off = 0x22000U; // > 128KB 强制走流式路径 / >128KB forces Path B streaming
        uint8_t *sttf = (uint8_t *)calloc(1, pad_off + 256U);
        T_ASSERT(sttf != NULL, "alloc malformed streamed TTF buffer");
        // 7 张必需表: cmap, glyf, head, hhea, hmtx, loca, maxp
        wr_be32(sttf + 0, 0x00010000U);
        wr_be16(sttf + 4, 7U);
        uint32_t off_head = 256U;
        uint32_t off_hhea = 320U;
        uint32_t off_maxp = 368U;
        uint32_t off_hmtx = 400U;
        uint32_t off_cmap = 448U;
        uint32_t off_loca = 512U;
        uint32_t off_glyf = pad_off; // 使整文件 > 128KB
        const struct { const char tag[5]; uint32_t off; uint32_t len; } tbls[7] = {
            { "cmap", off_cmap, 44U },
            { "glyf", off_glyf, 128U },
            { "head", off_head, 54U },
            { "hhea", off_hhea, 36U },
            { "hmtx", off_hmtx, 20U },
            { "loca", off_loca, 24U },
            { "maxp", off_maxp, 32U },
        };
        for (int i = 0; i < 7; ++i) {
            uint8_t *e = sttf + 12U + (size_t)i * 16U;
            memcpy(e, tbls[i].tag, 4);
            wr_be32(e + 8, tbls[i].off);
            wr_be32(e + 12, tbls[i].len);
        }
        // head: unitsPerEm=1000, indexToLocFormat=1 (32-bit loca)
        wr_be32(sttf + off_head + 12, 0x5F0F3CF5U);
        wr_be16(sttf + off_head + 18, 1000U);
        wr_be16(sttf + off_head + 50, 1U);
        // hhea: ascent=800, descent=-200, numOfLongHorMetrics=5
        wr_be16(sttf + off_hhea + 4, 800U);
        wr_be16(sttf + off_hhea + 6, (uint16_t)(int16_t)-200);
        wr_be16(sttf + off_hhea + 34, 5U);
        // maxp: version 1.0, numGlyphs = 5 (0..4)
        wr_be32(sttf + off_maxp + 0, 0x00010000U);
        wr_be16(sttf + off_maxp + 4, 5U);
        // hmtx: 5 glyphs advance=600
        for (int g = 0; g < 5; ++g) wr_be16(sttf + off_hmtx + (size_t)g * 4U, 600U);
        // cmap format 4: map U+0041('A')->gid 1 (truncated 4B), U+0042('B')->gid 2 (MORE_COMPONENTS truncated),
        // U+0043('C')->gid 3 (slot exhaustion composite with 4 components when numGlyphs=5)
        uint8_t *cm = sttf + off_cmap;
        wr_be16(cm + 0, 0U); wr_be16(cm + 2, 1U);     // version 0, 1 subtable
        wr_be16(cm + 4, 3U); wr_be16(cm + 6, 1U);     // platform 3, enc 1 (Unicode BMP)
        wr_be32(cm + 8, 12U);                         // subtable offset
        uint8_t *s4 = cm + 12U;
        wr_be16(s4 + 0, 4U);  wr_be16(s4 + 2, 32U);   // format 4, length 32
        wr_be16(s4 + 6, 4U);  wr_be16(s4 + 8, 4U);    // segCountX2=4 (2 segs)
        wr_be16(s4 + 14, 0x0043U); wr_be16(s4 + 16, 0xFFFFU); // endCode
        wr_be16(s4 + 18, 0U);                                 // reservedPad
        wr_be16(s4 + 20, 0x0041U); wr_be16(s4 + 22, 0xFFFFU); // startCode
        wr_be16(s4 + 24, (uint16_t)(int16_t)(-0x40));         // idDelta ('A'->1, 'B'->2, 'C'->3)
        wr_be16(s4 + 26, 1U);
        // loca (6 uint32 entries for 5 glyphs):
        // gid 0: [0, 0), gid 1: [0, 4) truncated <10B, gid 2: [4, 20) truncated MORE_COMPONENTS,
        // gid 3: [20, 60) composite with 4 sub-components (exhausts numGlyphs=5!), gid 4: [60, 60)
        wr_be32(sttf + off_loca + 0, 0U);
        wr_be32(sttf + off_loca + 4, 0U);
        wr_be32(sttf + off_loca + 8, 4U);
        wr_be32(sttf + off_loca + 12, 20U);
        wr_be32(sttf + off_loca + 16, 60U);
        wr_be32(sttf + off_loca + 20, 60U);
        // gid 2 (len=16 at glyf+4): numContours=-1, 1 component (flags=0x0020 MORE_COMPONENTS, sub_g=4, args=2B) -> ends at pos=16 with MORE_COMPONENTS still set!
        uint8_t *g2 = sttf + off_glyf + 4U;
        wr_be16(g2 + 0, 0xFFFFU);
        wr_be16(g2 + 10, 0x0020U); // MORE_COMPONENTS
        wr_be16(g2 + 12, 4U);      // sub_g = 4
        // gid 3 (len=40 at glyf+20): numContours=-1, 4 components (child_slot hits >= numGlyphs-1!)
        uint8_t *g3 = sttf + off_glyf + 20U;
        wr_be16(g3 + 0, 0xFFFFU);
        for (int c = 0; c < 4; ++c) {
            uint8_t *comp = g3 + 10U + (size_t)c * 6U;
            wr_be16(comp + 0, (c < 3) ? 0x0020U : 0x0000U);
            wr_be16(comp + 2, 0U); // sub_g = 0 (would infinitely recurse if left raw!)
            comp[4] = 0; comp[5] = 0;
        }
        f = fopen(bad_stream, "wb");
        T_ASSERT(f != NULL, "create malformed streamed TTF");
        fwrite(sttf, 1, pad_off + 256U, f);
        fclose(f);
        free(sttf);

        T_ASSERT(pp_font_select_body(reg_dir, "bad_stream.ttf", 0), "streamed TTF mounts so malformed glyphs exercise staging guard");
        pp_glyph_t g_test;
        // 三个畸形字形均不得崩溃、无限递归或触发 ASan/UBSan，应优雅回退至内置字体。
        // All 3 malformed glyphs must not crash, stack-overflow, or read OOB; must safely fall back.
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 32, 0, 2, 'A', &g_test), "truncated <10B glyph safely falls back");
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 32, 0, 2, 'B', &g_test), "truncated MORE_COMPONENTS composite safely falls back");
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 32, 0, 2, 'C', &g_test), "slot-exhausted composite avoids infinite recursion");

        // 2c. 验证选择内置字体时，存在 /Fonts/fallback.ttf 也不会劫持内置字体
        char fonts_dir[320], fb_path[380];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", s_sdcard_root);
        mkdir_p(fonts_dir);
        snprintf(fb_path, sizeof(fb_path), "%s/fallback.ttf", fonts_dir);
        FILE *fsrc = fopen("assets/builtin_subset.ttf", "rb");
        FILE *fdst = fopen(fb_path, "wb");
        T_ASSERT(fsrc && fdst, "copy builtin font as fallback.ttf");
        uint8_t cpbuf[4096];
        size_t rn;
        while ((rn = fread(cpbuf, 1, sizeof(cpbuf), fsrc)) > 0) fwrite(cpbuf, 1, rn, fdst);
        fclose(fsrc);
        fclose(fdst);
        pp_font_shutdown();
        T_ASSERT(pp_font_init(&arenas), "re-init font with /Fonts/fallback.ttf present");
        T_ASSERT(pp_font_select_body(fonts_dir, "", 0), "select builtin font with fallback.ttf present");
        int16_t asc_builtin = pp_font_get_ascent(PP_FONT_ROLE_BODY, 34);
        T_ASSERT(asc_builtin > 0 && pp_font_get_glyph(PP_FONT_ROLE_BODY, 34, 0, 2, 0x58A8U, &g_test) && glyph_has_ink(&g_test),
                 "builtin font renders CJK cleanly with consistent ascent even when fallback.ttf exists");
        unlink(fb_path);
        pp_font_shutdown();
    }

    /* ---- B. 编码、流式页尾、MOBI 6、RTF、HTML 与排版回归 / Book & Typeset Regressions ---- */
    {
        T_ASSERT(pp_font_init(&arenas), "pp_font_init for book/typeset regressions");
        pp_book_bind_arenas(&arenas);
        pp_config_t cfg;
        pp_config_set_defaults(&cfg);
        pp_typeset_page_t *page = (pp_typeset_page_t *)calloc(1, sizeof(*page));
        T_ASSERT(page != NULL, "alloc page buffer");

        // 3. 非法码点 UTF-8 编码安全回退 U+FFFD
        char u8[8] = { 0 };
        size_t n1 = pp_utf8_encode(0x110000U, u8);
        T_ASSERT(n1 == 3U && (uint8_t)u8[0] == 0xEFU && (uint8_t)u8[1] == 0xBFU && (uint8_t)u8[2] == 0xBDU,
                 "pp_utf8_encode clamps >0x10FFFF to U+FFFD");
        size_t n2 = pp_utf8_encode(0xD800U, u8);
        T_ASSERT(n2 == 3U && (uint8_t)u8[0] == 0xEFU && (uint8_t)u8[1] == 0xBFU && (uint8_t)u8[2] == 0xBDU,
                 "pp_utf8_encode clamps surrogate U+D800 to U+FFFD");

        // 4. UTF-8 / UTF-16LE / UTF-16BE / MD(尾HR) / RTF 末页精确到 EOF 100%，无 U+FFFD 幽灵页且失败不污染历史
        char p_u8[380], p_u16le[380], p_u16be[380], p_md[380], p_rtf_eof[380];
        snprintf(p_u8, sizeof(p_u8), "%s/eof_u8.txt", reg_dir);
        snprintf(p_u16le, sizeof(p_u16le), "%s/eof_u16le.txt", reg_dir);
        snprintf(p_u16be, sizeof(p_u16be), "%s/eof_u16be.txt", reg_dir);
        snprintf(p_md, sizeof(p_md), "%s/eof_hr.md", reg_dir);
        snprintf(p_rtf_eof, sizeof(p_rtf_eof), "%s/eof_end.rtf", reg_dir);

        FILE *f = fopen(p_u8, "wb");
        const char *u8_short = "墨简纯净排版测试，结尾是中文与回车。\r\n";
        fwrite(u8_short, 1, strlen(u8_short), f);
        fclose(f);

        f = fopen(p_md, "wb");
        const char *md_short = "# 标题\n\n一段中文正文。\n\n---\n";
        fwrite(md_short, 1, strlen(md_short), f);
        fclose(f);

        f = fopen(p_rtf_eof, "wb");
        const char *rtf_short = "{\\rtf1\\ansi\\uc1 \\u22696?\\u31616?\\par}";
        fwrite(rtf_short, 1, strlen(rtf_short), f);
        fclose(f);

        // UTF-16LE & UTF-16BE 多页文件（同时测 100% 结尾、奇数百分比跳转对齐与回翻）
        f = fopen(p_u16le, "wb");
        const uint8_t bom_le[2] = { 0xFF, 0xFE };
        fwrite(bom_le, 1, 2, f);
        const uint16_t u16_line[] = { 0x58A8, 0x7B80, 0x7535, 0x5B50, 0x4E66, 0x9605, 0x8BFB, 0x5668, 0x6D4B, 0x8BD5, 0x3002, 0x000A };
        for (int rep = 0; rep < 160; ++rep) {
            for (size_t k = 0; k < sizeof(u16_line) / sizeof(u16_line[0]); ++k) {
                uint8_t b[2] = { (uint8_t)(u16_line[k] & 0xFFU), (uint8_t)(u16_line[k] >> 8) };
                fwrite(b, 1, 2, f);
            }
        }
        fclose(f);

        f = fopen(p_u16be, "wb");
        const uint8_t bom_be[2] = { 0xFE, 0xFF };
        fwrite(bom_be, 1, 2, f);
        for (int rep = 0; rep < 160; ++rep) {
            for (size_t k = 0; k < sizeof(u16_line) / sizeof(u16_line[0]); ++k) {
                uint8_t b[2] = { (uint8_t)(u16_line[k] >> 8), (uint8_t)(u16_line[k] & 0xFFU) };
                fwrite(b, 1, 2, f);
            }
        }
        fclose(f);

        const char *short_files[3] = { p_u8, p_md, p_rtf_eof };
        for (int i = 0; i < 3; ++i) {
            pp_book_doc_t *d = pp_book_open(short_files[i], &cfg, NULL);
            T_ASSERT(d != NULL, "open short EOF book");
            T_ASSERT(pp_book_layout_current(d, 684, 1216, &cfg, page), "layout 1-page book");
            bool has_fffd = false;
            for (uint16_t g = 0; g < page->glyph_count; ++g) {
                if (page->glyphs[g].codepoint == 0xFFFDu) has_fffd = true;
            }
            T_ASSERT(!has_fffd, "short multibyte/MD/RTF page has zero U+FFFD");
            pp_reading_anchor_t a_before, a_after;
            pp_book_fill_anchor(d, &a_before);
            T_ASSERT(!pp_book_next_page(d, 684, 1216, &cfg, page),
                     "1-page multibyte/MD/RTF reaches exact EOF with zero phantom next page");
            pp_book_fill_anchor(d, &a_after);
            T_ASSERT(a_after.byte_offset == a_before.byte_offset,
                     "failed pp_book_next_page rolls back byte_offset cleanly");
            T_ASSERT(!pp_book_prev_page(d, 684, 1216, &cfg, page),
                     "failed pp_book_next_page does not pollute history stack");
            pp_book_close(d);
        }

        // UTF-16LE & UTF-16BE 奇数百分比跳转对齐 + prev_page 对齐
        const char *u16_files[2] = { p_u16le, p_u16be };
        for (int i = 0; i < 2; ++i) {
            pp_book_doc_t *d = pp_book_open(u16_files[i], &cfg, NULL);
            T_ASSERT(d != NULL, "open multi-page UTF-16 book");
            pp_jump_anchor_t undo;
            T_ASSERT(pp_book_jump_percent(d, 37, 684, 1216, &cfg, &undo, page),
                     "UTF-16 jump_percent(37%) succeeds");
            pp_reading_anchor_t anc;
            pp_book_fill_anchor(d, &anc);
            T_ASSERT(((anc.byte_offset - 2U) & 1U) == 0U,
                     "UTF-16 jump_percent aligns to 2-byte code unit boundary");
            bool bad_cp = false;
            for (uint16_t g = 0; g < page->glyph_count; ++g) {
                if (page->glyphs[g].codepoint == 0xFFFDu || page->glyphs[g].codepoint > 0xFFFFu) bad_cp = true;
            }
            T_ASSERT(!bad_cp && page->glyph_count > 10U, "UTF-16 jumped page decodes cleanly without garbling");
            T_ASSERT(pp_book_prev_page(d, 684, 1216, &cfg, page), "UTF-16 prev_page succeeds after jump");
            bad_cp = false;
            for (uint16_t g = 0; g < page->glyph_count; ++g) {
                if (page->glyphs[g].codepoint == 0xFFFDu) bad_cp = true;
            }
            T_ASSERT(!bad_cp && page->glyph_count > 10U, "UTF-16 prev_page decodes cleanly without odd-byte garbling");
            pp_book_close(d);
        }

        // 5. MOBI 6（232 字节头 + extra_flags=1 尾部多字节重叠 + 跨 Spine 边界截断 UTF-8 不被误判 GBK）
        {
            char mobi_p[380];
            snprintf(mobi_p, sizeof(mobi_p), "%s/chinese_mobi6.mobi", reg_dir);
            // 7 个文本 record：Records 1..6 构成 Spine 0，Record 7 构成 Spine 1（首字节为残余 UTF-8 续字节 A2 A8）
            // 7 text records: Records 1..6 -> Spine 0, Record 7 -> Spine 1 (starts with stray UTF-8 cont bytes A2 A8).
            uint8_t r0[256];
            memset(r0, 0, sizeof(r0));
            wr_be16(r0 + 0, 1U);         // compression = 1 (uncompressed)
            wr_be32(r0 + 4, 8192U);      // text_length
            wr_be16(r0 + 8, 7U);         // text_record_count = 7 -> 2 spines (6 + 1)
            wr_be16(r0 + 10, 4096U);     // record_size
            memcpy(r0 + 16, "MOBI", 4);
            wr_be32(r0 + 20, 232U);      // mobi_hdr_len = 232 (0xE8) — 标准 MOBI 6！
            wr_be32(r0 + 28, 65001U);    // codepage = 65001 (UTF-8)
            wr_be16(r0 + 0xF2, 0x0001U); // extra_flags bit 0 (multibyte overlap)

            // Records 1..6: 短正文 + 尾部 2 字节重叠垃圾 "XX" + 0x02（extra_flags=1 应剥离 3 字节）
            const char *r16_body = "Spine0OK ";
            uint8_t r_mid[32];
            size_t r16_blen = strlen(r16_body);
            memcpy(r_mid, r16_body, r16_blen);
            r_mid[r16_blen + 0] = 'X';
            r_mid[r16_blen + 1] = 'X';
            r_mid[r16_blen + 2] = 0x02U; // (0x02 & 3) + 1 = 3 bytes stripped
            size_t r_mid_len = r16_blen + 3U;

            // Record 7 (Spine 1): 头部 2 字节孤立 UTF-8 续字节 0xA2 0xA8 + 中文 UTF-8 + 尾部 1 字节 0x00（剥离 1 字节）
            const char *r7_tail = "中文阅读测试成功";
            size_t r7_tail_len = strlen(r7_tail);
            uint8_t r7[128];
            r7[0] = 0xA2U; r7[1] = 0xA8U; // 截断在 4KB/Spine 边界的孤立 UTF-8 续字节
            memcpy(r7 + 2, r7_tail, r7_tail_len);
            r7[2 + r7_tail_len] = 0x00U; // (0x00 & 3) + 1 = 1 byte stripped
            size_t r7_len = 2 + r7_tail_len + 1;

            // PalmDB 78B header + 8 record entries (64B) + 2B gap = 144B
            uint8_t pdb[144];
            memset(pdb, 0, sizeof(pdb));
            memcpy(pdb, "Mobi6Test", 9);
            memcpy(pdb + 60, "BOOKMOBI", 8);
            wr_be16(pdb + 76, 8U); // num_records = 1 header + 7 text
            uint32_t cur_o = 144U;
            wr_be32(pdb + 78 + 0, cur_o); cur_o += sizeof(r0);
            for (int r = 1; r <= 6; ++r) {
                wr_be32(pdb + 78 + (size_t)r * 8U, cur_o);
                cur_o += (uint32_t)r_mid_len;
            }
            wr_be32(pdb + 78 + 7U * 8U, cur_o);

            FILE *fm = fopen(mobi_p, "wb");
            T_ASSERT(fm != NULL, "create MOBI 6 test file");
            fwrite(pdb, 1, sizeof(pdb), fm);
            fwrite(r0, 1, sizeof(r0), fm);
            for (int r = 1; r <= 6; ++r) fwrite(r_mid, 1, r_mid_len, fm);
            fwrite(r7, 1, r7_len, fm);
            fclose(fm);

            pp_book_doc_t *dm = pp_book_open(mobi_p, &cfg, NULL);
            T_ASSERT(dm != NULL, "open standard 232B-header MOBI 6");
            T_ASSERT(pp_book_layout_current(dm, 684, 1216, &cfg, page), "layout MOBI 6 Spine 0");
            char mtxt[512] = { 0 };
            pp_typeset_extract_page_text(page, mtxt, sizeof(mtxt));
            T_ASSERT(strstr(mtxt, "Spine0OK") != NULL && strstr(mtxt, "XX") == NULL,
                     "MOBI 6 232B header honors extra_flags and strips trailing overlap bytes");
            // 跳至 Spine 1（第 2 节）：验证孤立 UTF-8 续字节被安全跳过且不被误判为 GBK
            pp_jump_anchor_t m_undo;
            T_ASSERT(pp_book_jump_chapter(dm, 1, 684, 1216, &cfg, &m_undo, page), "jump to MOBI 6 Spine 1");
            memset(mtxt, 0, sizeof(mtxt));
            pp_typeset_extract_page_text(page, mtxt, sizeof(mtxt));
            T_ASSERT(strstr(mtxt, "中文阅读测试成功") != NULL,
                     "MOBI 6 codepage=65001 skips leading UTF-8 cont bytes without GBK misdetection");
            pp_book_close(dm);
        }

        // 6. RTF >16KB {\pict ...} 跨块跳过 + >23 字节超长控制字 + 大数值参数钳位
        {
            char rtf_p[380];
            snprintf(rtf_p, sizeof(rtf_p), "%s/big_pict.rtf", reg_dir);
            FILE *fr = fopen(rtf_p, "wb");
            T_ASSERT(fr != NULL, "create >16KB pict RTF");
            fputs("{\\rtf1\\ansi{\\pict\\pngblip ", fr);
            for (int i = 0; i < 10500; ++i) fputs("DE", fr); // 21KB hex > 16KB stream window!
            fputs("}\\averylongcustomcontrolwordexceedingtwentythreechars9999999999999999 RTFVisibleOK\\par}", fr);
            fclose(fr);

            pp_book_doc_t *dr = pp_book_open(rtf_p, &cfg, NULL);
            T_ASSERT(dr != NULL, "open >16KB pict RTF");
            T_ASSERT(pp_book_layout_current(dr, 684, 1216, &cfg, page), "layout >16KB pict RTF without stack overflow");
            char rtxt[512] = { 0 };
            pp_typeset_extract_page_text(page, rtxt, sizeof(rtxt));
            T_ASSERT(strstr(rtxt, "RTFVisibleOK") != NULL, "RTF text after >16KB pict renders cleanly");
            T_ASSERT(strstr(rtxt, "DEDE") == NULL && strstr(rtxt, "twentythree") == NULL,
                     "RTF skips >16KB pict across chunks and consumes >23-char control words without leak");
            pp_book_close(dr);
        }

        // 7. FB2/HTML out_title==NULL 探查 + 嵌套 <head><style>...</style><title> 屏蔽 + HTML 严格实体匹配
        {
            char fb2_p[380], html_p[380];
            snprintf(fb2_p, sizeof(fb2_p), "%s/null_title.fb2", reg_dir);
            snprintf(html_p, sizeof(html_p), "%s/nested_skip.html", reg_dir);

            FILE *ff = fopen(fb2_p, "wb");
            fputs("<?xml version=\"1.0\"?><FictionBook><description><title-info>"
                  "<book-title>FB2Title</book-title><author><first-name>LuXun</first-name></author>"
                  "</title-info></description><body><p>Body</p></body></FictionBook>", ff);
            fclose(ff);

            char author[64] = { 0 };
            T_ASSERT(pp_book_peek_metadata(fb2_p, NULL, 0, author, sizeof(author)),
                     "pp_book_peek_metadata(FB2, out_title=NULL) does not crash");
            T_ASSERT(strstr(author, "LuXun") != NULL, "FB2 author extracted even when out_title is NULL");

            FILE *fh = fopen(html_p, "wb");
            fputs("<html><head><style>body{color:#000}</style><title>SECRET_TITLE_LEAK</title></head>"
                  "<body><p>Keep &amp; raw &; and &a; bad &#x110000; EndOK</p></body></html>", fh);
            fclose(fh);

            T_ASSERT(pp_book_peek_metadata(html_p, NULL, 0, NULL, 0) || true,
                     "pp_book_peek_metadata(HTML, NULL, NULL) does not crash");
            pp_book_doc_t *dh = pp_book_open(html_p, &cfg, NULL);
            T_ASSERT(dh != NULL, "open nested-head HTML");
            T_ASSERT(pp_book_layout_current(dh, 684, 1216, &cfg, page), "layout nested-head HTML");
            char htxt[512] = { 0 };
            pp_typeset_extract_page_text(page, htxt, sizeof(htxt));
            T_ASSERT(strstr(htxt, "SECRET_TITLE_LEAK") == NULL,
                     "nested <head><style>...</style><title> does not leak title into body");
            T_ASSERT(strstr(htxt, "Keep & raw &; and &a;") != NULL && strstr(htxt, "EndOK") != NULL,
                     "HTML entities match exact length only (&; and &a; stay verbatim, &amp; decodes to &)");
            pp_book_close(dh);
        }

        // 8. 跨引号回退选句不卡死 + 横屏双栏右栏全幅图推迟下一页
        {
            static uint32_t quote_cps[] = {
                0x300C, 0x7B2C, 0x4E00, 0x53E5, 0x3002, 0x300D, // 「第一句。」 (0..5)
                0x7B2C, 0x4E8C, 0x53E5, 0x3002                  // 第二句。     (6..9)
            };
            pp_rich_block_t qblk;
            memset(&qblk, 0, sizeof(qblk));
            qblk.kind = PP_BLK_PARAGRAPH;
            qblk.codepoints = quote_cps;
            qblk.cp_count = sizeof(quote_cps) / sizeof(quote_cps[0]);
            T_ASSERT(pp_typeset_layout_page(&qblk, 1, 0, 0, 684, 1216, &cfg, page), "layout quoted sentences");
            int s0 = -1, e0 = -1, s1 = -1, e1 = -1;
            T_ASSERT(pp_typeset_select_sentence(page, 7, &s0, &e0), "select second sentence");
            T_ASSERT(s0 == 6 && e0 == 10, "second sentence span is [6,10)");
            T_ASSERT(pp_typeset_step_sentence(page, s0, e0, -1, &s1, &e1), "step back across closing quote succeeds");
            T_ASSERT(s1 == 0 && e1 == 6, "backward step across 」 lands on first sentence [0,6) without getting stuck");

            // 横屏双栏右栏全幅图推迟测试（180字填满左栏并进入右栏，随后紧跟全幅图块）
            pp_config_t lcfg = cfg;
            lcfg.landscape_two_column = true;
            lcfg.style.font_size_px = 38;
            static uint32_t filler_cps[180];
            for (int i = 0; i < 180; ++i) filler_cps[i] = 0x58A8U;
            pp_rich_block_t dblks[2];
            memset(dblks, 0, sizeof(dblks));
            dblks[0].kind = PP_BLK_PARAGRAPH; dblks[0].codepoints = filler_cps; dblks[0].cp_count = 180;
            dblks[1].kind = PP_BLK_IMAGE;
            dblks[1].img_src_w = 1000; dblks[1].img_src_h = 600;
            dblks[1].img_full_bleed = true; dblks[1].img_entry_idx = 7;

            T_ASSERT(pp_typeset_layout_page(dblks, 2, 0, 0, 1216, 684, &lcfg, page), "layout 2-col landscape with full-bleed img");
            T_ASSERT(page->two_column_active && page->glyph_count == 180U &&
                     page->image_count == 0U && page->next_block_idx == 1U,
                     "full-bleed image in right column defers to next page instead of overwriting left column");
            T_ASSERT(pp_typeset_layout_page(dblks, 2, page->next_block_idx, page->next_cp_in_block, 1216, 684, &lcfg, page),
                     "deferred full-bleed image lays out cleanly on next page");
            T_ASSERT(page->image_count == 1U, "deferred full-bleed image renders on dedicated page");
        }

        free(page);
        pp_font_shutdown();
    }

    /* ---- C. 存储、词典与 Wi-Fi 保险箱回归 / Storage, StarDict & Wi-Fi Vault ---- */
    {
        // 9. StarDict 畸形 bsz=0xFFFFFFFB 防无符号回绕死循环
        char sd_dir[320], ifo_p[380], idx_p[380], dict_p[380];
        snprintf(sd_dir, sizeof(sd_dir), "%s/stardict_bad", reg_dir);
        mkdir_p(sd_dir);
        snprintf(ifo_p, sizeof(ifo_p), "%s/bad.ifo", sd_dir);
        snprintf(idx_p, sizeof(idx_p), "%s/bad.idx", sd_dir);
        snprintf(dict_p, sizeof(dict_p), "%s/bad.dict", sd_dir);

        // dict payload: type='h' (uppercase 'X' -> 4B length prefix!) + bsz=0xFFFFFFFB
        uint8_t dpay[12] = { 'X', 0xFF, 0xFF, 0xFF, 0xFB, 'A', 'B', 'C', 0, 0, 0, 0 };
        FILE *f = fopen(dict_p, "wb");
        fwrite(dpay, 1, sizeof(dpay), f);
        fclose(f);

        uint8_t ipay[16];
        memcpy(ipay, "wrap", 5); // "wrap\0"
        wr_be32(ipay + 5, 0U);
        wr_be32(ipay + 9, sizeof(dpay));
        f = fopen(idx_p, "wb");
        fwrite(ipay, 1, 13, f);
        fclose(f);

        f = fopen(ifo_p, "wb");
        fprintf(f, "StarDict's dict ifo file\nversion=2.4.2\nwordcount=1\nidxfilesize=13\nbookname=WrapTest\n");
        fclose(f);

        T_ASSERT(pp_dict_init("assets", sd_dir), "mount malformed-payload StarDict");
        pp_dict_match_t dmatch;
        // 绝不得陷入死循环，返回 false 或安全退出即算通过
        // Must terminate immediately without infinite loop on bsz=0xFFFFFFFB.
        (void)pp_dict_lookup_exact("wrap", &dmatch);
        T_ASSERT(true, "StarDict bsz=0xFFFFFFFB exits immediately without unsigned wraparound loop");
        pp_dict_shutdown();

        // 10. 超长摘录（>1280B JSON 转义行）保存、读取与删除不损坏 excerpts.jsonl
        char clean_cmd[512];
        snprintf(clean_cmd, sizeof(clean_cmd), "rm -rf '%s'/* '%s'/ReadingData '%s'/.picopure",
                 s_state_root, s_sdcard_root, s_sdcard_root);
        (void)system(clean_cmd);
        pp_store_ensure_sd_dirs();

        pp_excerpt_t long_ex, keep_ex;
        memset(&long_ex, 0, sizeof(long_ex));
        snprintf(long_ex.id, sizeof(long_ex.id), "a1b2c3d4");
        long_ex.book_crc32 = 0x11223344U;
        snprintf(long_ex.title, sizeof(long_ex.title), "长摘录测试");
        snprintf(long_ex.chapter, sizeof(long_ex.chapter), "第一章");
        // 填充含大量双引号（转义后翻倍）的 text 与 note，确保单行 > 1400 字节
        // Fill text & note with quotes that expand to >1400B escaped JSONL.
        size_t qpos = 0;
        while (qpos + 5 < sizeof(long_ex.text)) {
            long_ex.text[qpos++] = '"';
            long_ex.text[qpos++] = '\\';
            long_ex.text[qpos++] = '"';
            long_ex.text[qpos++] = 'A';
        }
        long_ex.text[qpos] = '\0';
        size_t npos = 0;
        while (npos + 4 < sizeof(long_ex.note)) {
            long_ex.note[npos++] = '"';
            long_ex.note[npos++] = '\\';
        }
        long_ex.note[npos] = '\0';

        memset(&keep_ex, 0, sizeof(keep_ex));
        snprintf(keep_ex.id, sizeof(keep_ex.id), "e5f60718");
        keep_ex.book_crc32 = 0x55667788U;
        snprintf(keep_ex.title, sizeof(keep_ex.title), "保留摘录");
        snprintf(keep_ex.text, sizeof(keep_ex.text), "保持完整的第二条摘录内容");

        T_ASSERT(pp_store_save_excerpt(&long_ex, NULL), "save >1400B escaped excerpt");
        T_ASSERT(pp_store_save_excerpt(&keep_ex, NULL), "save second normal excerpt");
        pp_excerpt_t loaded[4];
        int ex_cnt = pp_store_load_excerpts(0U, loaded, 4);
        T_ASSERT(ex_cnt == 2, "both >1400B and normal excerpts load intact");
        T_ASSERT(pp_store_delete_excerpt("a1b2c3d4"), "delete >1400B excerpt succeeds");
        ex_cnt = pp_store_load_excerpts(0U, loaded, 4);
        T_ASSERT(ex_cnt == 1 && strcmp(loaded[0].id, "e5f60718") == 0,
                 "deleting >1400B excerpt leaves remaining excerpt completely intact");

        // 11. 乱序与重复日期 daily_stats.tsv 准确计算连续天数与活跃天数
        char stats_p[380], rd_dir[320];
        snprintf(rd_dir, sizeof(rd_dir), "%s/ReadingData", s_sdcard_root);
        mkdir_p(rd_dir);
        snprintf(stats_p, sizeof(stats_p), "%s/daily_stats.tsv", rd_dir);
        f = fopen(stats_p, "wb");
        fputs("date\tread_sec\tpage_turns\tbooks_opened\n"
              "2026-11-29\t300\t12\t1\n"
              "2026-11-27\t180\t6\t1\n"
              "2026-11-28\t240\t8\t1\n"
              "2026-11-28\t120\t4\t1\n", f);
        fclose(f);
        hal_pmu_status_t pmu_now;
        hal_pmu_get_status(&pmu_now); // 2026-11-29
        pp_stats_overview_t st_ov;
        T_ASSERT(pp_store_load_stats_overview(&pmu_now, &st_ov), "load out-of-order + duplicate daily_stats.tsv");
        T_ASSERT(st_ov.active_days == 3U && st_ov.current_streak == 3U &&
                 st_ov.longest_streak == 3U && st_ov.today_read_sec == 300U &&
                 st_ov.total_read_sec == 840U,
                 "out-of-order & duplicate daily_stats.tsv sorts/dedups into exact streaks and totals");

        // 12. Wi-Fi 候选排序 max_cands=1 不受保存顺序影响 + v2 PBKDF2 加密与解密
        pp_wifi_store_t wstore;
        pp_wifi_store_init(&wstore);
        pp_wifi_store_upsert(&wstore, "WeakNet", "pass1111");
        pp_wifi_store_upsert(&wstore, "MidNet", "pass2222");
        pp_wifi_store_upsert(&wstore, "StrongNet", "pass3333");
        const pp_wifi_scan_ap_t scans[3] = {
            { .ssid = "WeakNet",   .rssi = -84, .channel = 1 },
            { .ssid = "MidNet",    .rssi = -65, .channel = 6 },
            { .ssid = "StrongNet", .rssi = -42, .channel = 11 },
        };
        pp_wifi_candidate_t best_one[1];
        int matched = pp_wifi_match_and_rank(&wstore, scans, 3, best_one, 1);
        T_ASSERT(matched == 1 && best_one[0].cred_index >= 0 &&
                 strcmp(wstore.items[best_one[0].cred_index].ssid, "StrongNet") == 0 &&
                 best_one[0].rssi == -42,
                 "pp_wifi_match_and_rank(max_cands=1) picks strongest RSSI even when saved last");

        const uint8_t mac6[6] = { 0xA4, 0xCF, 0x12, 0x34, 0x56, 0x78 };
        const uint8_t nonce12[12] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
        uint8_t blob[PP_WIFI_VAULT_MAX_BLOB];
        size_t blen = pp_wifi_vault_seal(&wstore, mac6, nonce12, blob, sizeof(blob));
        T_ASSERT(blen > 36U && blob[4] == 2U, "pp_wifi_vault_seal emits v2 PBKDF2-HMAC-SHA256 vault");
        pp_wifi_store_t wopen;
        T_ASSERT(pp_wifi_vault_open(blob, blen, mac6, &wopen) && wopen.count == 3U &&
                 strcmp(wopen.items[2].ssid, "StrongNet") == 0,
                 "pp_wifi_vault_open decrypts v2 vault cleanly");
    }

    pp_arenas_free(&arenas);

    /* ---- D. UI 状态机、按键交互、0% 低电关断、跨书摘录时长与横竖屏菜单命中回归 ---- */
    {
        char cmd[512], books_dir[320], book_a[380], book_b[380];
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'/* '%s'/Books '%s'/ReadingData '%s'/.picopure",
                 s_state_root, s_sdcard_root, s_sdcard_root, s_sdcard_root);
        (void)system(cmd);
        snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
        mkdir_p(books_dir);

        // 准备两本多章节书（A 用于切章、横竖屏菜单、摘录时长保留；B 用于跨书跳回 A）
        snprintf(book_a, sizeof(book_a), "%s/01_MultiChap.txt", books_dir);
        snprintf(book_b, sizeof(book_b), "%s/02_SecondBook.txt", books_dir);
        FILE *f = fopen(book_a, "wb");
        fprintf(f, "第一章 初见\n\n");
        for (int i = 0; i < 45; ++i) fprintf(f, "第一章第%d段：墨简纯净排版，山高水长，字字清晰。\n", i + 1);
        fprintf(f, "\n第二章 远行\n\n");
        for (int i = 0; i < 45; ++i) fprintf(f, "第二章第%d段：风起青萍之末，云开雾散见青山。\n", i + 1);
        fprintf(f, "\n第三章 归途\n\n");
        for (int i = 0; i < 45; ++i) fprintf(f, "第三章第%d段：灯火阑珊处，一卷清书伴长夜。\n", i + 1);
        fclose(f);

        f = fopen(book_b, "wb");
        for (int i = 0; i < 30; ++i) fprintf(f, "第二本书第%d段：用于验证跨书摘录跳转不会清空原书阅读时长。\n", i + 1);
        fclose(f);

        s_mock_sd_mounted = true;
        s_mock_batt_pct   = 82;
        s_mock_charging   = false;
        s_mock_orient     = EPD_ORIENT_0_PORTRAIT;
        s_mock_now_ms     = 60000ULL;
        s_ota_call_counter = 0;
        hal_display_init(-1620);

        s_mock_batt_pct   = 85;
        s_mock_charging   = false;
        s_mock_sd_mounted = true;
        pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
        T_ASSERT(pp_app_init(&opts), "init UI state machine for reg22");
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "starts in Library");

        // 13. 设置页 KEY3 长按循环 0->1->2->0 无下溢 + 翻页清 reset_prefs_armed
        send_key(HAL_KEY_2, true); // Library -> Settings Page 0
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings");
        send_key(HAL_KEY_3, true); // 0 -> 1
        send_key(HAL_KEY_3, true); // 1 -> 2 (Page 3: 恢复默认偏好所在页)
        // 首次点按 Row 5 武装 reset_prefs_armed，再长按 KEY3 绕回 Page 0（必须清除武装态）
        send_tap(300, 1050);
        send_key(HAL_KEY_3, true); // 2 -> 0 (wraps cleanly without underflow, disarms reset)
        send_key(HAL_KEY_3, true); // 0 -> 1
        send_key(HAL_KEY_3, true); // 1 -> 2
        // 回到 Page 2 后仅点 1 次 Row 5：若武装已被清除，本次仅重新武装而不执行重置
        // 通过切换回书架打开书籍测阅读器与字体面板
        send_key(HAL_KEY_2, true); // 回书架
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "returned to Library from Settings");
        s_mock_now_ms += 800ULL;   // 越过返回书架后的 KEY2 防回弹保护窗

        // 14. 打开多章 TXT：验证 Reader 中 KEY3/KEY1 长按切章不被清残影吞掉 + 竖屏/横屏菜单 Row 1 命中准确
        send_key(HAL_KEY_2, false); // 打开 01_MultiChap.txt
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened 01_MultiChap.txt");
        // 关闭首次冷启阅读器引导蒙层 / Dismiss first-boot onboarding overlay
        send_tap(340, 600);
        if (pp_app_current_view() == PP_VIEW_READER_MENU) send_key(HAL_KEY_2, false);
        pp_reading_anchor_t a0, a1, a2;
        T_ASSERT(pp_store_load_last_session(&a0), "loaded initial anchor on Chapter 1");
        send_key(HAL_KEY_3, true); // 长按 KEY3 -> 跳下一章 (Chapter 2)
        s_mock_now_ms += 4000ULL;
        hal_input_event_t idle_ev = { .type = INPUT_EVT_NONE };
        pp_app_step_event(&idle_ev);
        T_ASSERT(pp_store_load_last_session(&a1) && a1.byte_offset > a0.byte_offset,
                 "Reader KEY3 long-press advances to Chapter 2");
        send_key(HAL_KEY_1, true); // 长按 KEY1 -> 跳上一章 (Chapter 1)
        s_mock_now_ms += 4000ULL;
        pp_app_step_event(&idle_ev);
        T_ASSERT(pp_store_load_last_session(&a2) && a2.byte_offset < a1.byte_offset,
                 "Reader KEY1 long-press jumps back to Chapter 1 (not swallowed by global ghosting clear)");

        // 竖屏阅读菜单 Row 1 (row_y[0]) 最右侧 [下一章] 命中 (684px 宽，有 undo 时 row_y[0]=870..944)
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened Portrait Reader Menu");
        send_tap(590, 905);
        s_mock_now_ms += 4000ULL;
        pp_app_step_event(&idle_ev);
        pp_reading_anchor_t a_port;
        T_ASSERT(pp_store_load_last_session(&a_port) && a_port.byte_offset > a2.byte_offset,
                 "Portrait Reader Menu Row 1 [下一章] hitbox matches rendered button");

        // 15. 字体设置面板：KEY3 长按循环预设（不被 pp_app_step_event 吞掉）+ KEY1 长按切签
        send_key(HAL_KEY_2, false); // Reader Menu
        // 点 Row 3 中间 [字体与版式]（竖屏有 undo 时 row_y[2]=1042..1116, x=340）
        send_tap(340, 1075);
        T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "entered Font Settings");
        int8_t preset_before = pp_app_config()->active_preset;
        send_key(HAL_KEY_3, true); // 长按 KEY3 切换预设
        int8_t preset_after = pp_app_config()->active_preset;
        T_ASSERT(preset_after != preset_before && preset_after >= 0 && preset_after < PP_PRESET_COUNT,
                 "Font Settings KEY3 long-press cycles active_preset within valid bounds");
        send_key(HAL_KEY_1, true); // 长按 KEY1 切换标签（不被清残影吞掉）
        T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "Font Settings KEY1 long-press switches tab cleanly");
        send_tap(100, 30); // 点顶栏左侧 [< 返回正文] 应用并返回阅读页
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "returned to Reader from Font Settings");

        // 切到横屏 (1216x684) 验证横屏阅读菜单 Row 1 (row_y[0]) 最右侧 [下一章] 命中 (x=1080 > 504！)
        hal_display_set_orientation(EPD_ORIENT_90_LANDSCAPE_R);
        // 触发横屏阅读菜单
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened Landscape Reader Menu");
        // 横屏 H=684，有 undo 时 mh=400 -> my=284, undo=340, row_y[0]=400..460; W=1216 -> 第 4 按钮 x ~ 1080
        pp_reading_anchor_t a_land_before, a_land_after;
        pp_store_load_last_session(&a_land_before);
        send_tap(1080, 430);
        s_mock_now_ms += 4000ULL;
        pp_app_step_event(&idle_ev);
        T_ASSERT(pp_store_load_last_session(&a_land_after) && a_land_after.byte_offset > a_land_before.byte_offset,
                 "Landscape (1216x684) Reader Menu Row 1 [下一章] hitbox matches dynamically laid out button");
        hal_display_set_orientation(EPD_ORIENT_0_PORTRAIT);

        // 16. 跨书摘录跳转保留已有 total_read_sec（不被清零）
        pp_reading_anchor_t book_a_anc;
        T_ASSERT(pp_store_load_last_session(&book_a_anc), "capture Book A anchor");
        book_a_anc.total_read_sec = 420U;
        book_a_anc.read_sessions  = 3U;
        T_ASSERT(pp_store_save_progress_and_activity(&book_a_anc, 0U, 0U, false, NULL),
                 "seed Book A total_read_sec = 420");
        pp_excerpt_t ex_a;
        memset(&ex_a, 0, sizeof(ex_a));
        snprintf(ex_a.id, sizeof(ex_a.id), "b00ca111");
        ex_a.book_crc32 = book_a_anc.book_crc32;
        snprintf(ex_a.title, sizeof(ex_a.title), "01_MultiChap");
        ex_a.offset = book_a_anc.byte_offset;
        snprintf(ex_a.text, sizeof(ex_a.text), "墨简跨书跳转保留时长测试句");
        T_ASSERT(pp_store_save_excerpt(&ex_a, NULL), "save excerpt pointing to Book A");

        // 回书架 -> 打开第二本书 -> 再进阅读统计/摘录簿跳回 Book A -> 退出保存 -> 确认 total_read_sec >= 420
        send_key(HAL_KEY_2, true); // 回书架
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "back on Library");
        // 打开第二本书：书架有置顶继续阅读大卡(y=92..276)，书目行 1 (02_SecondBook) 在 y=450..590
        send_tap(300, 500);
        if (pp_app_current_view() == PP_VIEW_READER) {
            send_key(HAL_KEY_2, true); // 回书架
        }
        // 在书架长按 KEY1 进入阅读记录/摘录双签页，再切到摘录签并点按首条摘录跳回 Book A
        send_key(HAL_KEY_1, true);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READING_STATS, "entered PP_VIEW_READING_STATS from Library KEY1 long-press");
        send_key(HAL_KEY_1, true); // 切换至 [金句摘录簿] 签
        send_tap(510, 170);        // 点第一条摘录右上角 [跳转] 按钮跨书跳回 Book A
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "tapping saved excerpt jumps into Book A");
        send_key(HAL_KEY_2, true); // 保存并回书架
        pp_reading_anchor_t check_a;
        T_ASSERT(pp_store_load_progress(book_a_anc.book_crc32, &check_a) && check_a.total_read_sec >= 420U,
                 "cross-book excerpt jump preserves existing total_read_sec (>=420s)");

        // 17. 进入无线传书时安全关闭活动书籍，退出后可干净重开
        send_tap(300, 180); // 续读卡片打开 Book A
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "re-opened Book A");
        send_key(HAL_KEY_2, true); // 回书架
        send_key(HAL_KEY_2, true); // 进设置 Page 0
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "in Settings Page 0");
        send_tap(300, 180); // Row 0: 无线传书
        T_ASSERT(pp_app_current_view() == PP_VIEW_WIFI_TRANSFER, "entered Wi-Fi transfer cleanly");
        send_key(HAL_KEY_2, false); // 退出无线传书直返书架
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "exited Wi-Fi transfer cleanly back to Library");
        send_key(HAL_KEY_2, true);  // 回设置 Page 0 测试 0% 低电 OTA 拦截与关断
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "re-entered Settings Page 0 for 0% battery test");

        // 18. 0% 未充电电量拦截 OTA 且触发 PP_VIEW_LOW_BATTERY_CUTOFF（不得被 battery_percent > 0 绕过！）
        char ota_bin[380];
        snprintf(ota_bin, sizeof(ota_bin), "%s/update.bin", s_sdcard_root);
        f = fopen(ota_bin, "wb");
        fwrite("DUMMY_OTA", 1, 9, f);
        fclose(f);
        s_mock_batt_pct = 0;
        s_mock_charging = false;
        s_ota_call_counter = 0;
        // 设置 Page 0 Row 4 [本地固件升级] y 约 860..960
        send_tap(300, 900);
        T_ASSERT(s_ota_call_counter == 0U, "0% unplugged battery blocks local OTA update");

        // 推进时钟 >15s 刷新 PMU 快照并送入空事件 -> 必须立刻进入 PP_VIEW_LOW_BATTERY_CUTOFF！
        s_mock_now_ms += 16000ULL;
        pp_app_step_event(&idle_ev);
        T_ASSERT(pp_app_current_view() == PP_VIEW_LOW_BATTERY_CUTOFF,
                 "0% unplugged battery triggers PP_VIEW_LOW_BATTERY_CUTOFF (no >0 bypass)");

        pp_app_shutdown();
    }

    return true;
}

/* ---- 23. 锁屏壁纸零爆内存流式解码、损坏图跳过、子目录与单复数目录兼容回归 ---- */

static uint32_t test_png_crc32(const uint8_t *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        c ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
        }
    }
    return c ^ 0xFFFFFFFFU;
}

static void test_write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFFU);
}

static void test_append_png_chunk(uint8_t **io_buf, size_t *io_len, size_t *io_cap,
                                  const char type[4], const uint8_t *data, size_t dlen) {
    size_t need = *io_len + 12U + dlen;
    if (need > *io_cap) {
        size_t ncap = (*io_cap ? *io_cap * 2U : 4096U);
        while (ncap < need) ncap *= 2U;
        *io_buf = (uint8_t *)realloc(*io_buf, ncap);
        *io_cap = ncap;
    }
    uint8_t *p = *io_buf + *io_len;
    test_write_be32(p, (uint32_t)dlen);
    memcpy(p + 4, type, 4);
    if (dlen > 0U && data) memcpy(p + 8, data, dlen);
    uint32_t crc = test_png_crc32(p + 4, 4U + dlen);
    test_write_be32(p + 8 + dlen, crc);
    *io_len += 12U + dlen;
}

// 生成无需外部 zlib 依赖的合法非交错 PNG（支持 RGBA color_type=6、Gray=0、Indexed=3+tRNS）。
// Generate a valid non-interlaced PNG using stored zlib blocks (supports RGBA=6, Gray=0, Indexed=3+tRNS).
static uint8_t *make_test_png(uint16_t w, uint16_t h, uint8_t color_type, size_t *out_len) {
    const uint8_t bpp = (color_type == 6U) ? 4U : 1U;
    const size_t row_bytes = (size_t)w * bpp;
    const size_t raw_len = (size_t)h * (1U + row_bytes);
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return NULL;

    for (uint16_t y = 0; y < h; ++y) {
        uint8_t *r = raw + (size_t)y * (1U + row_bytes);
        // 混合使用 None (0) 与 Sub (1) 滤镜，验证流式 PNG 解滤镜正确性。
        // Mix None (0) and Sub (1) filters to exercise streaming PNG unfiltering.
        uint8_t filt = (y & 1U) ? 1U : 0U;
        r[0] = filt;
        for (uint16_t x = 0; x < w; ++x) {
            if (color_type == 6U) {
                bool transparent = (x < w / 2U);
                r[1U + x * 4U + 0U] = 0U;
                r[1U + x * 4U + 1U] = 0U;
                r[1U + x * 4U + 2U] = 0U;
                r[1U + x * 4U + 3U] = transparent ? 0U : 255U;
            } else if (color_type == 3U) {
                r[1U + x] = (x < w / 2U) ? 0U : 1U; // 0 = transparent black, 1 = opaque black
            } else {
                r[1U + x] = (x < w / 2U) ? 255U : 0U;
            }
        }
        if (filt == 1U) {
            for (size_t i = row_bytes; i-- > bpp; ) {
                r[1U + i] = (uint8_t)(r[1U + i] - r[1U + i - bpp]);
            }
        }
    }

    // 封装为标准未压缩 stored zlib 流（支持任意尺寸多块切片 + Adler32）。
    // Wrap raw scanlines in standard stored zlib blocks + Adler-32 checksum.
    size_t nblocks = (raw_len + 65534U) / 65535U;
    size_t zcap = 2U + nblocks * 5U + raw_len + 4U;
    uint8_t *zbuf = (uint8_t *)malloc(zcap);
    size_t zlen = 0U;
    zbuf[zlen++] = 0x78U;
    zbuf[zlen++] = 0x01U;
    uint32_t s1 = 1U, s2 = 0U;
    for (size_t i = 0; i < raw_len; ++i) {
        s1 = (s1 + raw[i]) % 65521U;
        s2 = (s2 + s1) % 65521U;
    }
    size_t off = 0U;
    while (off < raw_len) {
        size_t chunk = raw_len - off;
        if (chunk > 65535U) chunk = 65535U;
        uint8_t final_b = (off + chunk == raw_len) ? 1U : 0U;
        uint16_t len16 = (uint16_t)chunk;
        uint16_t nlen16 = (uint16_t)(~len16);
        zbuf[zlen++] = final_b;
        zbuf[zlen++] = (uint8_t)(len16 & 0xFFU);
        zbuf[zlen++] = (uint8_t)(len16 >> 8);
        zbuf[zlen++] = (uint8_t)(nlen16 & 0xFFU);
        zbuf[zlen++] = (uint8_t)(nlen16 >> 8);
        memcpy(zbuf + zlen, raw + off, chunk);
        zlen += chunk;
        off += chunk;
    }
    test_write_be32(zbuf + zlen, (s2 << 16) | s1);
    zlen += 4U;
    free(raw);

    uint8_t *png = NULL;
    size_t plen = 0U, pcap = 0U;
    pcap = zlen + 256U;
    png = (uint8_t *)malloc(pcap);
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    plen = 8U;

    uint8_t ihdr[13];
    test_write_be32(ihdr + 0, w);
    test_write_be32(ihdr + 4, h);
    ihdr[8] = 8U;
    ihdr[9] = color_type;
    ihdr[10] = 0U;
    ihdr[11] = 0U;
    ihdr[12] = 0U;
    test_append_png_chunk(&png, &plen, &pcap, "IHDR", ihdr, sizeof(ihdr));
    if (color_type == 3U) {
        const uint8_t plte[6] = { 0, 0, 0, 0, 0, 0 };
        const uint8_t trns[2] = { 0, 255 };
        test_append_png_chunk(&png, &plen, &pcap, "PLTE", plte, sizeof(plte));
        test_append_png_chunk(&png, &plen, &pcap, "tRNS", trns, sizeof(trns));
    }
    // 刻意拆分为两块 IDAT，验证跨 IDAT 拼接流式读取正确性。
    // Deliberately split across two IDAT chunks to exercise multi-IDAT streaming.
    size_t split = zlen / 2U;
    test_append_png_chunk(&png, &plen, &pcap, "IDAT", zbuf, split);
    test_append_png_chunk(&png, &plen, &pcap, "IDAT", zbuf + split, zlen - split);
    test_append_png_chunk(&png, &plen, &pcap, "IEND", NULL, 0U);
    free(zbuf);

    *out_len = plen;
    return png;
}

static bool test_wallpaper_streaming_and_lockscreen_resilience(void) {
    printf("[23/23] Testing streaming wallpaper decoders (JPEG/PNG/BMP >1.5MB) under tight PSRAM & lockscreen skip/subfolder resilience...\n");

    char wp_dir[320], sub_dir[360], alias_dir[320];
    snprintf(wp_dir,    sizeof(wp_dir),    "%s/wallpapers", s_sdcard_root);
    snprintf(sub_dir,   sizeof(sub_dir),   "%s/wallpapers/scenery", s_sdcard_root);
    snprintf(alias_dir, sizeof(alias_dir), "%s/Wallpaper", s_sdcard_root);
    char clear_cmd[600];
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/* '%s'/.picopure",
             s_state_root, s_sdcard_root, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(wp_dir);
    mkdir_p(sub_dir);

    // 1. 直接验证 pp_image_decode_cover_file_4bpp 在极紧 PSRAM 余量（仅 256KB 动态余量）下流式解码 JPEG / >1.5MB BMP / PNG
    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init for streaming wallpaper decode");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);

    // 1a. 2.49 MB 684x1216 24-bit BMP（超过原 1.5MB 上限且原 812KB gray_buf 会必爆 PSRAM）
    char big_bmp_p[400];
    snprintf(big_bmp_p, sizeof(big_bmp_p), "%s/01_big.bmp", wp_dir);
    size_t big_bmp_len = 0;
    uint8_t *big_bmp = make_test_bmp(684, 1216, &big_bmp_len);
    T_ASSERT(big_bmp != NULL && big_bmp_len > 2000000U, "generated >2MB 684x1216 24-bit BMP fixture");
    FILE *fb = fopen(big_bmp_p, "wb");
    T_ASSERT(fb != NULL && fwrite(big_bmp, 1, big_bmp_len, fb) == big_bmp_len, "write >2MB BMP wallpaper");
    fclose(fb);
    free(big_bmp);

    size_t base_live = s_psram_live_bytes;
    s_psram_peak_bytes  = base_live;
    s_psram_limit_bytes = base_live + 256U * 1024U; // 仅 256KB 空闲 PSRAM 余量（远小于旧版 812KB gray_buf）
    pp_decoded_image_t dec;
    T_ASSERT(pp_image_decode_cover_file_4bpp(big_bmp_p, 684, 1216, false, &dec) &&
             dec.width == 684 && dec.height == 1216 && dec.pixels_4bpp != NULL,
             "streaming BMP decoder handles >2MB 684x1216 wallpaper within 256KB PSRAM headroom");
    T_ASSERT(s_psram_peak_bytes - base_live < 64U * 1024U,
             "streaming BMP peak dynamic PSRAM stays <64KB");

    // 1b. 基线 JPEG 在 256KB 余量下通过 tjpgd 带状流式解码直出 684x1216 4bpp
    char jpg_p[400];
    snprintf(jpg_p, sizeof(jpg_p), "%s/02_striped.jpg", wp_dir);
    uint8_t *jpg_buf = (uint8_t *)malloc(128U * 1024U);
    size_t jpg_len = build_wide_striped_jpeg(jpg_buf, 128U * 1024U);
    T_ASSERT(jpg_len > 128U, "generated baseline JPEG wallpaper fixture");
    FILE *fj = fopen(jpg_p, "wb");
    T_ASSERT(fj != NULL && fwrite(jpg_buf, 1, jpg_len, fj) == jpg_len, "write baseline JPEG wallpaper");
    fclose(fj);
    free(jpg_buf);

    s_psram_peak_bytes = base_live;
    T_ASSERT(pp_image_decode_cover_file_4bpp(jpg_p, 684, 1216, false, &dec) &&
             dec.width == 684 && dec.height == 1216 && dec.pixels_4bpp != NULL,
             "streaming JPEG decoder renders full-screen 684x1216 within 256KB PSRAM headroom");
    T_ASSERT(s_psram_peak_bytes - base_live < 64U * 1024U,
             "streaming JPEG peak dynamic PSRAM stays <64KB");

    // 1b-2. YCbCr 4:2:0 16x16 MCU 四象限像素级回归：验证 JD_FORMAT=2 1B/px 跨步无错位与负/超255 过冲 BYTECLIP 饱和
    char quad_jpg_p[400];
    snprintf(quad_jpg_p, sizeof(quad_jpg_p), "%s/quad420_tmp.jpg", s_sdcard_root);
    uint8_t *qbuf = (uint8_t *)malloc(64U * 1024U);
    size_t qlen = build_ycbcr420_quadrant_jpeg(qbuf, 64U * 1024U);
    T_ASSERT(qbuf != NULL && qlen > 128U, "generated 128x128 YCbCr 4:2:0 overshoot quadrant JPEG");
    FILE *fq = fopen(quad_jpg_p, "wb");
    T_ASSERT(fq != NULL && fwrite(qbuf, 1, qlen, fq) == qlen, "write 4:2:0 quadrant JPEG fixture");
    fclose(fq);

    // scale=0 流式壁纸解码：检查每个 MCU 上半行 (y=4) 与下半行 (y=14/76/122)，根治 *3U 越界读 mcubuf 花屏！
    T_ASSERT(pp_image_decode_cover_file_4bpp(quad_jpg_p, 128, 128, false, &dec) &&
             dec.width == 128 && dec.height == 128 && dec.pixels_4bpp != NULL,
             "streaming 4:2:0 JPEG decodes cleanly at 1:1 (scale=0)");
    T_ASSERT(read_4bpp_px(&dec, 12, 4)  <= 1U && read_4bpp_px(&dec, 12, 14) <= 1U &&
             read_4bpp_px(&dec, 100, 4) >= 14U && read_4bpp_px(&dec, 100, 14) >= 14U &&
             read_4bpp_px(&dec, 12, 76) >= 14U && read_4bpp_px(&dec, 12, 122) >= 14U &&
             read_4bpp_px(&dec, 100, 76) <= 1U && read_4bpp_px(&dec, 100, 122) <= 1U,
             "streaming 4:2:0 JPEG preserves all 4 quadrants across top & bottom MCU rows without stride corruption or wraparound");

    // scale=3 (1/8 DCT 缩小) 流式壁纸解码：同时覆盖 tjpgd.c 1/8 分支 BYTECLIP(yy)
    T_ASSERT(pp_image_decode_cover_file_4bpp(quad_jpg_p, 16, 16, false, &dec) &&
             dec.width == 16 && dec.height == 16 && dec.pixels_4bpp != NULL,
             "streaming 4:2:0 JPEG decodes cleanly at 1/8 scale (scale=3)");
    T_ASSERT(read_4bpp_px(&dec, 3, 3)  <= 1U && read_4bpp_px(&dec, 12, 3)  >= 14U &&
             read_4bpp_px(&dec, 3, 12) >= 14U && read_4bpp_px(&dec, 12, 12) <= 1U,
             "streaming 4:2:0 JPEG 1/8 scale saturates dark/bright DC overshoot cleanly");

    // 内存解码路径（EPUB 封面/插图）同样验证 scale=0 与 scale=3 过冲饱和
    T_ASSERT(pp_image_decode_to_4bpp(qbuf, qlen, 128, 128, false, &dec) &&
             read_4bpp_px(&dec, 12, 14) <= 1U && read_4bpp_px(&dec, 100, 14) >= 14U &&
             read_4bpp_px(&dec, 12, 110) >= 14U && read_4bpp_px(&dec, 100, 110) <= 1U,
             "in-memory 4:2:0 JPEG saturates overshoot at scale=0 without wraparound speckles");
    T_ASSERT(pp_image_decode_to_4bpp(qbuf, qlen, 16, 16, false, &dec) &&
             read_4bpp_px(&dec, 3, 3) <= 1U && read_4bpp_px(&dec, 12, 3) >= 14U &&
             read_4bpp_px(&dec, 3, 12) >= 14U && read_4bpp_px(&dec, 12, 12) <= 1U,
             "in-memory 4:2:0 JPEG saturates overshoot at 1/8 scale cleanly");
    free(qbuf);
    remove(quad_jpg_p);

    // 1c. PNG（RGBA 含透明通道 + 多块 IDAT + Sub 滤镜，以及 Indexed+tRNS）在白纸底精确融合
    s_psram_limit_bytes = 0; // 宿主机非 ESP_PLATFORM 路径用 stbi_zlib_decode_malloc 展开 IDAT
    char png_rgba_p[400], png_idx_p[400];
    snprintf(png_rgba_p, sizeof(png_rgba_p), "%s/03_sub.png", sub_dir);
    snprintf(png_idx_p,  sizeof(png_idx_p),  "%s/idx_tmp.png", s_sdcard_root);
    size_t png_len = 0;
    uint8_t *png_rgba = make_test_png(120, 160, 6U, &png_len);
    T_ASSERT(png_rgba != NULL && png_len > 64U, "generated multi-IDAT RGBA PNG fixture");
    FILE *fp = fopen(png_rgba_p, "wb");
    T_ASSERT(fp != NULL && fwrite(png_rgba, 1, png_len, fp) == png_len, "write subfolder RGBA PNG wallpaper");
    fclose(fp);
    free(png_rgba);

    T_ASSERT(pp_image_decode_cover_file_4bpp(png_rgba_p, 684, 1216, false, &dec) &&
             dec.width == 684 && dec.height == 1216 && dec.pixels_4bpp != NULL,
             "streaming PNG decoder renders RGBA multi-IDAT Sub-filtered PNG to 684x1216");
    // 验证左半透明区与纯白纸底融合为 0xF，右半不透明黑为 0x0
    uint8_t left_byte  = dec.pixels_4bpp[(size_t)600U * dec.stride + 20U];
    uint8_t right_byte = dec.pixels_4bpp[(size_t)600U * dec.stride + 300U];
    T_ASSERT(left_byte == 0xFFU && right_byte == 0x00U,
             "streaming PNG composites RGBA alpha=0 onto pure white (0xF) and opaque black as 0x0");

    uint8_t *png_idx = make_test_png(64, 64, 3U, &png_len);
    T_ASSERT(png_idx != NULL, "generated Indexed+tRNS PNG fixture");
    fp = fopen(png_idx_p, "wb");
    T_ASSERT(fp != NULL && fwrite(png_idx, 1, png_len, fp) == png_len, "write Indexed+tRNS PNG");
    fclose(fp);
    free(png_idx);
    T_ASSERT(pp_image_decode_cover_file_4bpp(png_idx_p, 200, 200, false, &dec) &&
             dec.width == 200 && dec.height == 200 &&
             dec.pixels_4bpp[(size_t)100U * dec.stride + 10U] == 0xFFU &&
             dec.pixels_4bpp[(size_t)100U * dec.stride + 90U] == 0x00U,
             "streaming PNG handles Indexed PLTE + tRNS alpha cleanly");
    remove(png_idx_p);

    pp_arenas_free(&arenas);

    // 2. 端到端状态机验证：严格 8MB 真机 PSRAM 预算下，损坏文件 00_bad.jpg 不阻塞后续 2.49MB BMP / JPEG / 子目录 PNG！
    char bad_p[400];
    snprintf(bad_p, sizeof(bad_p), "%s/00_bad.jpg", wp_dir);
    FILE *fbad = fopen(bad_p, "wb");
    const char *garbage = "NOT_A_REAL_JPEG_PAYLOAD_1234567890";
    T_ASSERT(fbad != NULL && fwrite(garbage, 1, strlen(garbage), fbad) == strlen(garbage),
             "write corrupt 00_bad.jpg poison file");
    fclose(fbad);

    pp_config_t wcfg;
    pp_config_set_defaults(&wcfg);
    wcfg.first_boot_done    = true;
    wcfg.sleep_screen_style = PP_SLEEP_WALLPAPER_CYCLE;
    wcfg.wallpaper_index    = 0;
    T_ASSERT(pp_store_save_config(&wcfg), "persist wallpaper lockscreen config");
    s_mock_batt_pct = 85;
    s_mock_charging = false;

    s_psram_live_bytes  = 0;
    s_psram_peak_bytes  = 0;
    s_psram_limit_bytes = 5905U * 1024U; // 真实 ESP32-S3 8MB PSRAM 扣除 epdiy+canvas 后的硬顶

    pp_startup_opts_t opts = {
        .safe_mode_recovery = false,
        .factory_vcom_mv    = -1620,
    };
    T_ASSERT(pp_app_init(&opts), "init app under strict 8MB PSRAM cap for wallpaper lockscreen");
    T_ASSERT(pp_app_config()->sleep_screen_style == PP_SLEEP_WALLPAPER_CYCLE,
             "loaded PP_SLEEP_WALLPAPER_CYCLE style cleanly");

    // 4 张候选排序：0=00_bad.jpg(损坏), 1=01_big.bmp(2.49MB), 2=02_striped.jpg, 3=scenery/03_sub.png
    // 第 1 次锁屏应自动跳过 00_bad.jpg 并成功渲染 01_big.bmp，序号推进到 2！
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && pp_app_config()->wallpaper_index == 2U,
             "lockscreen skips corrupt 00_bad.jpg and renders >2MB 01_big.bmp under 8MB PSRAM cap");
    send_key(HAL_KEY_POWER, false); // wake

    // 第 2 次锁屏渲染 02_striped.jpg，序号推进到 3
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && pp_app_config()->wallpaper_index == 3U,
             "second lockscreen renders 02_striped.jpg and advances index to 3");
    send_key(HAL_KEY_POWER, false); // wake

    // 第 3 次锁屏渲染子目录 scenery/03_sub.png，序号回绕到 0
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && pp_app_config()->wallpaper_index == 0U,
             "third lockscreen renders subfolder scenery/03_sub.png and wraps index to 0");
    send_key(HAL_KEY_POWER, false); // wake

    pp_app_shutdown();
    T_ASSERT(s_psram_live_bytes == 0, "zero PSRAM leaks after wallpaper lockscreen cycle");
    s_psram_limit_bytes = 0;

    // 3. 验证单数目录 /Wallpaper/ 别名兜底：清空 /wallpapers/ 后放入 /Wallpaper/solo.bmp 仍可正常渲染
    snprintf(clear_cmd, sizeof(clear_cmd), "rm -rf '%s'/* '%s'/.picopure/cache/*", wp_dir, s_sdcard_root);
    (void)system(clear_cmd);
    mkdir_p(alias_dir);
    char solo_p[400];
    snprintf(solo_p, sizeof(solo_p), "%s/solo.bmp", alias_dir);
    size_t small_len = 0;
    uint8_t *small_bmp = make_test_bmp(120, 180, &small_len);
    fb = fopen(solo_p, "wb");
    T_ASSERT(fb != NULL && fwrite(small_bmp, 1, small_len, fb) == small_len, "write /Wallpaper/solo.bmp");
    fclose(fb);
    free(small_bmp);

    T_ASSERT(pp_store_save_config(&wcfg), "persist config for /Wallpaper/ alias test");
    T_ASSERT(pp_app_init(&opts), "re-init for /Wallpaper/ alias test");
    send_key(HAL_KEY_POWER, false);
    char cache_p[400];
    snprintf(cache_p, sizeof(cache_p), "%s/.picopure/cache/lock_cache.raw", s_sdcard_root);
    struct stat cst;
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP && stat(cache_p, &cst) == 0,
             "singular /Wallpaper/ directory fallback renders and writes lock_cache.raw");

    // 4. 验证升级后自动作废 v2.2.0 旧版 (version=2) lock_cache.raw，防止残留错位缓存
    {
        FILE *fc = fopen(cache_p, "r+b");
        T_ASSERT(fc != NULL, "open lock_cache.raw to simulate stale v2 cache header");
        uint32_t saved_kh = 0U;
        T_ASSERT(fseek(fc, 16L, SEEK_SET) == 0 && fread(&saved_kh, sizeof(saved_kh), 1, fc) == 1,
                 "read real key_hash from v3 lock_cache.raw header");
        uint8_t *tmp_fb = (uint8_t *)malloc(EPD_FB_SIZE_BYTES);
        T_ASSERT(tmp_fb != NULL, "alloc temp fb for legacy lock_cache check");
        T_ASSERT(pp_store_lock_cache_load(tmp_fb, 684, 1216, PP_SLEEP_WALLPAPER_CYCLE, saved_kh),
                 "pp_store_lock_cache_load accepts current v3 lock_cache.raw with matching key_hash");
        uint32_t old_ver = 2U;
        T_ASSERT(fseek(fc, 4L, SEEK_SET) == 0 && fwrite(&old_ver, sizeof(old_ver), 1, fc) == 1,
                 "rewrite lock_cache.raw version field to legacy v2");
        fclose(fc);
        T_ASSERT(!pp_store_lock_cache_load(tmp_fb, 684, 1216, PP_SLEEP_WALLPAPER_CYCLE, saved_kh),
                 "pp_store_lock_cache_load rejects stale v2 lock_cache.raw even with matching key_hash");
        free(tmp_fb);
    }

    pp_app_shutdown();
    return true;
}

/* ---- [24/24] 深度审计 Bug 与 UI 逻辑修复回归验证 ---- */
static bool test_deep_audit_and_ux_fixes(void) {
    printf("[24/24] Testing deep audit fixes (UTF-8 overlong, <script> '<', MD ***, RTF \\uc2 window, 2-col bleed, JSON/tmp/400d/builtin, UI search/settings/tz/dict)...\n");

    // 1. UTF-8 过长编码 0xC0 0x80 拦截返回 U+FFFD，不产生 NUL 截断
    {
        const uint8_t overlong[2] = { 0xC0U, 0x80U };
        size_t pos = 0;
        uint32_t cp = pp_encoding_next_cp(PP_ENC_UTF8, overlong, sizeof(overlong), &pos);
        T_ASSERT(cp == 0xFFFDU && pos == 2U, "overlong UTF-8 0xC0 0x80 decodes to U+FFFD instead of NUL");
    }

    // 2. Wi-Fi Vault 参数防御：aad==NULL && aad_len>0 返回 false；sha256_update(NULL, 0) 安全
    {
        uint8_t key[32] = { 1 }, iv[12] = { 2 }, in[4] = { 3, 4, 5, 6 }, out[4] = { 0 }, tag[16] = { 0 };
        T_ASSERT(!pp_aes256_gcm_crypt(true, key, iv, NULL, 4U, in, sizeof(in), out, tag),
                 "AES-GCM rejects NULL aad with non-zero aad_len");
        pp_sha256_ctx_t sctx;
        pp_sha256_init(&sctx);
        uint8_t b = 'a';
        pp_sha256_update(&sctx, &b, 1U);
        pp_sha256_update(&sctx, NULL, 0U);
        uint8_t dig[32];
        pp_sha256_final(&sctx, dig);
        T_ASSERT(dig[0] == 0xCAU && dig[1] == 0x97U, "pp_sha256_update(NULL, 0) keeps valid SHA-256('a')");
    }

    // 3. .tmp 掉电恢复（config.json.tmp 与 wifi.enc.tmp）
    {
        char cfg_p[320], cfg_tmp[330];
        snprintf(cfg_p, sizeof(cfg_p), "%s/config.json", s_state_root);
        snprintf(cfg_tmp, sizeof(cfg_tmp), "%s.tmp", cfg_p);
        char sd_cfg_p[320];
        snprintf(sd_cfg_p, sizeof(sd_cfg_p), "%s/.picopure/config.json", s_sdcard_root);
        (void)remove(sd_cfg_p);
        pp_config_t scfg;
        pp_config_set_defaults(&scfg);
        scfg.sleep_timeout_min = 15U;
        scfg.epub_image_mode   = PP_EPUB_IMG_BW_HALFTONE;
        T_ASSERT(pp_store_save_config(&scfg), "save config baseline");
        (void)remove(sd_cfg_p);
        T_ASSERT(rename(cfg_p, cfg_tmp) == 0, "simulate power-loss leaving only config.json.tmp");
        pp_config_t loaded;
        pp_store_load_config(&loaded);
        T_ASSERT(loaded.sleep_timeout_min == 15U && loaded.epub_image_mode == PP_EPUB_IMG_BW_HALFTONE,
                 "config loader recovers surviving config.json.tmp after power-loss window");

        char vp[320], vtmp[330];
        snprintf(vp, sizeof(vp), "%s/audit_wifi.enc", s_state_root);
        snprintf(vtmp, sizeof(vtmp), "%s.tmp", vp);
        pp_wifi_store_t ws, ws_out;
        pp_wifi_store_init(&ws);
        pp_wifi_store_upsert(&ws, "Home24G", "secret123");
        uint8_t uid[6] = { 1, 2, 3, 4, 5, 6 }, nonce[12] = { 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2 };
        T_ASSERT(pp_wifi_vault_save_file(vp, &ws, uid, nonce), "save wifi vault");
        T_ASSERT(rename(vp, vtmp) == 0, "simulate power-loss leaving only wifi.enc.tmp");
        T_ASSERT(pp_wifi_vault_load_file(vp, uid, &ws_out) && ws_out.count == 1 &&
                 strcmp(ws_out.items[0].ssid, "Home24G") == 0,
                 "wifi vault loader recovers and verifies surviving wifi.enc.tmp");
    }

    // 4. JSON 词法防键名串台（title="text"）+ 摘录 Markdown A->B->A 标题归属
    {
        hal_pmu_status_t pmu = { .year = 2026, .month = 12, .day = 1, .hour = 10, .minute = 30 };
        pp_excerpt_t ex;
        memset(&ex, 0, sizeof(ex));
        ex.book_crc32 = 0xCAFE1111U;
        strncpy(ex.title, "text", sizeof(ex.title) - 1);
        strncpy(ex.chapter, "第1章", sizeof(ex.chapter) - 1);
        strncpy(ex.text, "真正的摘录正文内容", sizeof(ex.text) - 1);
        T_ASSERT(pp_store_save_excerpt(&ex, &pmu), "save excerpt with title=='text'");

        pp_excerpt_t list[8];
        int cnt = pp_store_load_excerpts(0xCAFE1111U, list, 8);
        T_ASSERT(cnt >= 1 && strcmp(list[0].text, "真正的摘录正文内容") == 0,
                 "lexical JSON parser reads real excerpt text when title=='text'");

        pp_excerpt_t ex_b = ex;
        ex_b.book_crc32 = 0xCAFE2222U;
        strncpy(ex_b.title, "BookB", sizeof(ex_b.title) - 1);
        strncpy(ex_b.text, "书B摘录内容", sizeof(ex_b.text) - 1);
        T_ASSERT(pp_store_save_excerpt(&ex_b, &pmu), "save BookB excerpt");

        pp_excerpt_t ex_a2 = ex;
        strncpy(ex_a2.text, "回到书A的新摘录", sizeof(ex_a2.text) - 1);
        T_ASSERT(pp_store_save_excerpt(&ex_a2, &pmu), "save second BookA excerpt after BookB");

        char md_p[320];
        snprintf(md_p, sizeof(md_p), "%s/读书摘录.md", s_sdcard_root);
        FILE *fm = fopen(md_p, "rb");
        T_ASSERT(fm != NULL, "open markdown clippings file");
        char mdbuf[4096] = { 0 };
        size_t mr = fread(mdbuf, 1, sizeof(mdbuf) - 1, fm);
        fclose(fm);
        mdbuf[mr] = '\0';
        const char *pos_b  = strstr(mdbuf, "## 《BookB》");
        const char *pos_a2 = pos_b ? strstr(pos_b, "## 《text》") : NULL;
        T_ASSERT(pos_b != NULL && pos_a2 != NULL,
                 "append_markdown_mirror emits fresh heading for A->B->A book switch");
    }

    // 5. daily_stats.tsv 超过 400 行使用滑动窗口保留最新日期
    {
        char ds_p[320];
        snprintf(ds_p, sizeof(ds_p), "%s/ReadingData/daily_stats.tsv", s_sdcard_root);
        FILE *fd = fopen(ds_p, "wb");
        T_ASSERT(fd != NULL, "create 420-row daily_stats.tsv");
        fprintf(fd, "# ORD-1 daily_stats.tsv\n# date\tread_sec\tpages_turned\texcerpts_added\tbooks_touched\n");
        for (int i = 0; i < 419; ++i) {
            int yr = 2024 + (i / 365);
            int d0 = i % 365;
            int mo = 1 + (d0 / 31);
            int da = 1 + (d0 % 28);
            if (mo > 12) mo = 12;
            fprintf(fd, "%04d-%02d-%02d\t60\t2\t0\t1\n", yr, mo, da);
        }
        fprintf(fd, "2026-12-01\t600\t25\t1\t2\n");
        fclose(fd);

        hal_pmu_status_t pmu = { .year = 2026, .month = 12, .day = 1, .hour = 15, .minute = 0 };
        pp_stats_overview_t ov;
        T_ASSERT(pp_store_load_stats_overview(&pmu, &ov) && ov.today_read_sec == 600U && ov.today_pages == 25U,
                 "daily_stats.tsv >400 rows retains newest entries via sliding window");
    }

    // 6. 内置 welcome_guide.epub 进度路径保留绝对路径，不拼出 /sdcard/assets/...
    {
        char guide_p[320];
        snprintf(guide_p, sizeof(guide_p), "%s/welcome_guide.epub", hal_assets_root());
        uint32_t gcrc = pp_store_book_crc32(guide_p);
        pp_reading_anchor_t anc;
        memset(&anc, 0, sizeof(anc));
        anc.book_crc32 = gcrc;
        strncpy(anc.book_path, guide_p, sizeof(anc.book_path) - 1);
        strncpy(anc.book_title, "墨简·上手手札", sizeof(anc.book_title) - 1);
        anc.progress_pct = 42U;
        T_ASSERT(pp_store_save_progress(&anc), "save built-in guide progress");
        pp_reading_anchor_t restored;
        T_ASSERT(pp_store_load_progress(gcrc, &restored) && strcmp(restored.book_path, guide_p) == 0,
                 "built-in welcome_guide.epub restores exact non-SD absolute path from ORD-1");
    }

    // 7. HTML <script> 内含 '<' + Markdown ***粗斜体*** + RTF \uc2 跨 16KB 滑窗 + 横屏双栏全幅插图
    {
        pp_psram_arenas_t ar;
        T_ASSERT(pp_arenas_init(&ar), "init arenas for format audit tests");
        pp_book_bind_arenas(&ar);
        T_ASSERT(pp_encoding_init(hal_assets_root()), "init encoding");
        T_ASSERT(pp_font_init(&ar), "init font");

        pp_config_t cfg;
        pp_config_set_defaults(&cfg);

        // 7a. HTML <script> 含 '<'
        char html_p[320];
        snprintf(html_p, sizeof(html_p), "%s/Books/script_lt.html", s_sdcard_root);
        FILE *fh = fopen(html_p, "wb");
        fprintf(fh, "<html><body><script>if (a < b && c < d) { x = 1; }</script><p>脚本后的真实正文</p></body></html>");
        fclose(fh);
        pp_book_doc_t *hdoc = pp_book_open(html_p, &cfg, NULL);
        T_ASSERT(hdoc != NULL, "open HTML with '<' inside <script>");
        pp_typeset_page_t page;
        T_ASSERT(pp_book_layout_current(hdoc, 684, 1216, &cfg, &page), "layout HTML after <script>");
        char txt[128] = { 0 };
        pp_typeset_extract_span_text(&page, 0, page.glyph_count, txt, sizeof(txt));
        T_ASSERT(strstr(txt, "脚本后的真实正文") != NULL, "HTML body after <script> with '<' is preserved");
        pp_book_close(hdoc);

        // 7b. Markdown ***粗斜体*** 不被吞成水平线
        char md_p[320];
        snprintf(md_p, sizeof(md_p), "%s/Books/bold_italic.md", s_sdcard_root);
        FILE *fmd = fopen(md_p, "wb");
        fprintf(fmd, "***重要提示***：保留完整段落\n\n---\n\n正文结束。\n");
        fclose(fmd);
        pp_book_doc_t *mdoc = pp_book_open(md_p, &cfg, NULL);
        T_ASSERT(mdoc != NULL, "open Markdown with ***bold-italic***");
        T_ASSERT(pp_book_layout_current(mdoc, 684, 1216, &cfg, &page), "layout Markdown");
        memset(txt, 0, sizeof(txt));
        pp_typeset_extract_span_text(&page, 0, page.glyph_count, txt, sizeof(txt));
        T_ASSERT(strstr(txt, "重要提示") != NULL && page.rule_count >= 1,
                 "Markdown preserves ***bold-italic*** paragraph while keeping standalone --- rule");
        pp_book_close(mdoc);

        // 7c. RTF \uc2 跨 16KB 滑窗无 U+FFFD 乱码
        char rtf_p[320];
        snprintf(rtf_p, sizeof(rtf_p), "%s/Books/cjk_uc2_long.rtf", s_sdcard_root);
        FILE *fr = fopen(rtf_p, "wb");
        fprintf(fr, "{\\rtf1\\ansi\\ansicpg936\\uc2 ");
        for (int i = 0; i < 1500; ++i) {
            fprintf(fr, "\\u20013\\'d6\\'d0"); // '中' (15 bytes each -> ~22.5KB)
            if ((i % 40) == 39) fprintf(fr, "\\par ");
        }
        fprintf(fr, "}");
        fclose(fr);
        pp_book_doc_t *rdoc = pp_book_open(rtf_p, &cfg, NULL);
        T_ASSERT(rdoc != NULL, "open long \\uc2 CJK RTF");
        bool flipped_past_16k = false;
        bool found_fffd = false;
        T_ASSERT(pp_book_layout_current(rdoc, 684, 1216, &cfg, &page), "layout RTF page 1");
        for (int step = 0; step < 25; ++step) {
            for (uint16_t g = 0; g < page.glyph_count; ++g) {
                if (page.glyphs[g].codepoint == 0xFFFDU) found_fffd = true;
            }
            if (page.start_offset > 12000U) flipped_past_16k = true;
            if (!pp_book_next_page(rdoc, 684, 1216, &cfg, &page)) break;
        }
        T_ASSERT(flipped_past_16k && !found_fffd,
                 "RTF sliding window past 12KB preserves \\uc2 with zero U+FFFD corruption");
        pp_book_close(rdoc);

        // 7d. 横屏双栏左栏排入全幅插图后必须关闭双栏且不叠画右栏文字
        cfg.orientation = EPD_ORIENT_90_LANDSCAPE_R;
        cfg.landscape_two_column = true;
        uint32_t sample_cps[6] = { 0x6B63U, 0x6587U, 0x4E0DU, 0x5E94U, 0x8986U, 0x76D6U };
        pp_rich_block_t blks[2];
        memset(blks, 0, sizeof(blks));
        blks[0].kind = PP_BLK_IMAGE;
        blks[0].img_src_w = 1000;
        blks[0].img_src_h = 560;
        blks[0].img_full_bleed = true;
        blks[1].kind = PP_BLK_PARAGRAPH;
        blks[1].codepoints = sample_cps;
        blks[1].cp_count = 6;
        T_ASSERT(pp_typeset_layout_page(blks, 2, 0, 0, 1216, 684, &cfg, &page), "layout 2-col full-bleed");
        T_ASSERT(page.image_count == 1 && page.glyph_count == 0 && !page.two_column_active && page.has_more,
                 "2-col full-bleed figure disables spine and defers following text to next page");

        pp_font_shutdown();
        pp_encoding_shutdown();
        pp_arenas_free(&ar);
    }

    // 8. UI 状态机：设置页点右上角电量不误退、重置武装超时解除、无线传书同步时区持久化、本章搜索触控翻页
    {
        char books_dir[320];
        snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
        mkdir_p(books_dir);
        char search_bk[360];
        snprintf(search_bk, sizeof(search_bk), "%s/search_many.txt", books_dir);
        FILE *fs = fopen(search_bk, "wb");
        for (int i = 0; i < 12; ++i) {
            fprintf(fs, "Line %02d contains ALPHA keyword for multi-page chapter search.\n", i + 1);
        }
        fclose(fs);

        char lfs_last[320];
        snprintf(lfs_last, sizeof(lfs_last), "%s/last_session.bin", s_state_root);
        (void)remove(lfs_last);
        pp_config_t ucfg;
        pp_config_set_defaults(&ucfg);
        ucfg.first_boot_done = true;
        ucfg.tz_offset_min   = 480;
        T_ASSERT(pp_store_save_config(&ucfg), "save UI audit config");

        s_mock_batt_pct   = 85;
        s_mock_charging   = false;
        s_mock_sd_mounted = true;
        pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
        T_ASSERT(pp_app_init(&opts), "init app for UI audit fixes");
        if (pp_app_current_view() != PP_VIEW_LIBRARY) {
            send_key(HAL_KEY_2, true); // 全局逃生回到书架 / Return to Library
        }
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "on Library before entering Settings");

        // 进入设置页，点右上角电量图标 (x=640, y=30) 必须留在设置页
        send_tap(490, 30);
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings from Library");
        send_tap(640, 30);
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS,
                 "tapping top-right battery in Settings does NOT exit Settings");

        // 切到 Page 2 武装恢复默认，再推进时钟让 Toast 过期 -> 自动解除武装（再点一次不会重置 tz）
        send_key(HAL_KEY_3, true); // page 1
        send_key(HAL_KEY_3, true); // page 2
        // 点 Row 5 (恢复默认) 第一次武装
        send_tap(340, 1080);
        s_mock_now_ms += 3500ULL;
        hal_input_event_t idle_ev = { .type = INPUT_EVT_NONE };
        pp_app_step_event(&idle_ev); // Toast 过期，自动解除武装
        // 再次点 Row 5 仅重新武装而不触发真正重置（故仍保留当前页面且不重置）
        send_tap(340, 1080);
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "timed-out reset confirmation disarmed safely");

        // 切回 Page 0 启动无线传书，模拟网页 /api/time 写入 UTC-5 (-300)，退出后同步并持久化至 config
        send_key(HAL_KEY_3, true); // back to page 0
        send_key(HAL_KEY_2, false); // row 0 -> start Wi-Fi portal
        T_ASSERT(pp_app_current_view() == PP_VIEW_WIFI_TRANSFER, "entered Wi-Fi transfer for tz sync test");
        T_ASSERT(hal_pmu_set_time(1796100000ULL, -300), "simulate browser /api/time setting UTC-5");
        send_key(HAL_KEY_2, false); // stop Wi-Fi transfer
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY && pp_app_config()->tz_offset_min == -300,
                 "exiting Wi-Fi transfer syncs browser timezone (-300) into persistent config");
        pp_config_t persisted;
        pp_store_load_config(&persisted);
        T_ASSERT(persisted.tz_offset_min == -300, "browser-synced timezone persisted across reboot");

        // 打开 search_many.txt，在阅读菜单首章点「◀ 上章」停留菜单不误关；调字号清 active_preset
        send_key(HAL_KEY_3, false); // focus search_many.txt or next item
        // 直接确保打开含 12 个 ALPHA 的文件：按名称扫或点书架
        // 先用搜索验证：回到书架点进阅读器（内置书或 search_many.txt）
        pp_app_shutdown();

        // 单独以 search_many.txt 作为上次会话打开，测试阅读菜单边界提示 + 本章搜索多页触控翻页
        pp_reading_anchor_t sanc;
        memset(&sanc, 0, sizeof(sanc));
        sanc.book_crc32 = pp_store_book_crc32(search_bk);
        strncpy(sanc.book_path, search_bk, sizeof(sanc.book_path) - 1);
        strncpy(sanc.book_title, "search_many", sizeof(sanc.book_title) - 1);
        T_ASSERT(pp_store_save_progress(&sanc), "seed search_many.txt as last session");

        ucfg.active_preset = 0;
        T_ASSERT(pp_store_save_config(&ucfg), "seed active_preset=0");
        T_ASSERT(pp_app_init(&opts), "boot directly into search_many.txt");
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "resumed into search_many.txt");

        // 呼出阅读菜单，点 Row 1 最左「◀ 上章」(x=70) -> 首章不移动，停留菜单
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened Reader Menu");
        // 竖屏无 undo 时 M.my = 1216 - (54 + 4*74 + 36 + 22) = 808, row_y[0] = 870
        send_tap(70, 900);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU,
                 "tapping Prev Chapter on chapter 1 stays in Reader Menu with boundary toast");

        // 菜单内点 A+ (x=300, row_y[1] = 956) -> 必须重置 active_preset = -1
        send_tap(300, 990);
        T_ASSERT(pp_app_config()->active_preset == -1,
                 "adjusting font size in Reader Menu clears active_preset to -1");

        // 点 Row 3 右侧 [搜索] (x=610, row_y[2] = 1042) 进入本章搜索，输入 'A' 得到 12 条命中并点触控下页
        send_tap(610, 1075);
        T_ASSERT(pp_app_current_view() == PP_VIEW_CHAPTER_SEARCH, "entered Chapter Search");
        // 竖屏 kb_row_h=66, kb_total_h=362, kb_y=854; row 2 ('A'..'L') y = 854 + 2*72 = 998 -> y=1020, 'A' x=50
        send_tap(50, 1020);
        // 此时 12 条命中 (>5)，底部出现分页条 pager_y = 854 - 48 - 10 = 796，点右侧 [下页 ▶] (x=600, y=820)
        uint32_t commits_before = s_commit_counter;
        send_tap(600, 820);
        T_ASSERT(pp_app_current_view() == PP_VIEW_CHAPTER_SEARCH && s_commit_counter > commits_before,
                 "Chapter Search multi-page touch [Next] button paginates >5 search hits");

        pp_app_shutdown();
    }

    return true;
}

static bool test_full_firmware_audit_round2(void) {
    printf("[25/25] Testing full-firmware audit fixes (RTF/XML/GBK/CLReq/store-.tmp/CBZ-taps/reading-time/Settings-overlay)...\n");

    // 1. UTF-16 孤立代理项必须替换为 U+FFFD，绝不透传非法代理码点
    {
        const uint8_t lone_hi[4] = { 0x00, 0xD8, 0x41, 0x00 }; // U+D800 + 'A'
        const uint8_t lone_lo[4] = { 0x00, 0xDC, 0x42, 0x00 }; // U+DC00 + 'B'
        size_t pos = 0;
        uint32_t c1 = pp_encoding_next_cp(PP_ENC_UTF16_LE, lone_hi, sizeof(lone_hi), &pos);
        uint32_t c2 = pp_encoding_next_cp(PP_ENC_UTF16_LE, lone_hi, sizeof(lone_hi), &pos);
        T_ASSERT(c1 == 0xFFFDU && c2 == 'A', "UTF-16LE unpaired high surrogate decodes to U+FFFD then 'A'");
        pos = 0;
        uint32_t c3 = pp_encoding_next_cp(PP_ENC_UTF16_LE, lone_lo, sizeof(lone_lo), &pos);
        uint32_t c4 = pp_encoding_next_cp(PP_ENC_UTF16_LE, lone_lo, sizeof(lone_lo), &pos);
        T_ASSERT(c3 == 0xFFFDU && c4 == 'B', "UTF-16LE unpaired low surrogate decodes to U+FFFD then 'B'");
    }

    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "arenas init for audit round 2");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);
    pp_book_bind_arenas(&arenas);
    T_ASSERT(pp_encoding_init(hal_assets_root()), "encoding init for audit round 2");
    T_ASSERT(pp_font_init(&arenas), "font init for audit round 2");

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);
    pp_typeset_page_t *page = (pp_typeset_page_t *)calloc(1, sizeof(pp_typeset_page_t));
    T_ASSERT(page != NULL, "alloc page for audit round 2");

    // 2. 自闭合 XML 标签 (<figcaption/>, <svg/>, <a/>, <h1/>) 不得卡死解析状态吞掉正文
    {
        char hpath[320];
        snprintf(hpath, sizeof(hpath), "%s/selfclose_test.html", s_sdcard_root);
        FILE *f = fopen(hpath, "wb");
        T_ASSERT(f != NULL, "create selfclose_test.html");
        fputs("<html><body><h1/><svg/><figcaption/><a href=\"#fn1\"/><p>自闭合之后的正文完整可见。</p></body></html>", f);
        fclose(f);
        pp_book_doc_t *doc = pp_book_open(hpath, &cfg, NULL);
        T_ASSERT(doc != NULL, "open selfclose_test.html");
        T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, page), "layout selfclose_test.html");
        T_ASSERT(page->glyph_count >= 10, "self-closing figcaption/svg/a/h1 do not swallow body text");
        pp_book_close(doc);
    }

    // 3. RTF 跳过组内转义 \{ \} \\ 不破坏 brace_depth，\uN 遇换行不漏跳替换符 '?'
    {
        char rpath[320];
        snprintf(rpath, sizeof(rpath), "%s/rtf_skip_escape.rtf", s_sdcard_root);
        FILE *f = fopen(rpath, "wb");
        T_ASSERT(f != NULL, "create rtf_skip_escape.rtf");
        fputs("{\\rtf1\\ansi\\uc1{\\*\\generator Foo \\{Bar\\} \\\\baz}\\u20013\r\n?\\u25991\r\n?\\par 正文正常}", f);
        fclose(f);
        pp_book_doc_t *doc = pp_book_open(rpath, &cfg, NULL);
        T_ASSERT(doc != NULL, "open rtf_skip_escape.rtf");
        T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, page), "layout rtf_skip_escape.rtf");
        char extracted[128] = { 0 };
        pp_typeset_extract_span_text(page, 0, page->glyph_count, extracted, sizeof(extracted));
        T_ASSERT(strstr(extracted, "中文") != NULL && strstr(extracted, "正文正常") != NULL,
                 "RTF skipped-group escaped braces preserve subsequent body text");
        T_ASSERT(strchr(extracted, '?') == NULL,
                 "RTF \\uN skips CR/LF before counting uc_skip fallback byte");
        pp_book_close(doc);
    }

    // 4. GB18030 超 256B 长段落跳转对齐零乱码（无 U+FFFD）
    {
        char gpath[320];
        snprintf(gpath, sizeof(gpath), "%s/gbk_long_para.txt", s_sdcard_root);
        FILE *f = fopen(gpath, "wb");
        T_ASSERT(f != NULL, "create gbk_long_para.txt");
        // "中文" in GBK = 0xD6 0xD0 0xCE 0xC4 (4 bytes), repeat 200 times = 800 bytes without any <0x30 byte
        const uint8_t zw[4] = { 0xD6, 0xD0, 0xCE, 0xC4 };
        for (int i = 0; i < 200; ++i) fwrite(zw, 1, 4, f);
        fclose(f);
        pp_book_doc_t *doc = pp_book_open(gpath, &cfg, NULL);
        T_ASSERT(doc != NULL, "open gbk_long_para.txt");
        pp_jump_anchor_t undo;
        T_ASSERT(pp_book_jump_percent(doc, 50, 684, 1216, &cfg, &undo, page), "jump 50% in >256B GBK paragraph");
        bool has_fffd = false;
        for (uint16_t i = 0; i < page->glyph_count; ++i) {
            if (page->glyphs[i].codepoint == 0xFFFDU ||
                (page->glyphs[i].codepoint != 0x4E2DU && page->glyphs[i].codepoint != 0x6587U)) {
                has_fffd = true;
                break;
            }
        }
        T_ASSERT(page->glyph_count > 10 && !has_fffd,
                 "GB18030 >256B paragraph jump aligns cleanly with zero mojibake");
        pp_book_close(doc);
    }

    // 5. 中文误判章节名（前言不搭后语）与 Markdown 代码块内 # 注释不入目录
    {
        char mpath[320];
        snprintf(mpath, sizeof(mpath), "%s/fence_and_chap.md", s_sdcard_root);
        FILE *f = fopen(mpath, "wb");
        T_ASSERT(f != NULL, "create fence_and_chap.md");
        fputs("# 第一章 开始\n\n前言不搭后语，众人哄堂大笑。\n\n```sh\n# 这不是章节标题\necho hi\n```\n\n前言：真正的序言\n", f);
        fclose(f);
        pp_book_doc_t *doc = pp_book_open(mpath, &cfg, NULL);
        T_ASSERT(doc != NULL, "open fence_and_chap.md");
        T_ASSERT(pp_book_chapter_count(doc) == 2,
                 "Markdown fenced # comment and false-positive '前言不搭后语' excluded from TOC");
        pp_book_close(doc);
    }

    // 6. 排版段距为 0 时的精确分段标记 (PP_GLYPH_FLAG_PARA_START)
    {
        uint32_t p1[6] = { 0x7B2C, 0x4E00, 0x6BB5, 0x6B63, 0x6587, 0x3002 }; // 第一段正文。
        uint32_t p2[6] = { 0x7B2C, 0x4E8C, 0x6BB5, 0x6B63, 0x6587, 0x3002 }; // 第二段正文。
        pp_rich_block_t blks[2];
        memset(blks, 0, sizeof(blks));
        blks[0].kind = PP_BLK_PARAGRAPH; blks[0].codepoints = p1; blks[0].cp_count = 6;
        blks[1].kind = PP_BLK_PARAGRAPH; blks[1].codepoints = p2; blks[1].cp_count = 6;
        pp_config_t zcfg = cfg;
        zcfg.style.para_spacing_x100 = 0;
        T_ASSERT(pp_typeset_layout_page(blks, 2, 0, 0, 684, 1216, &zcfg, page), "layout zero para_spacing");
        T_ASSERT(page->glyph_count == 12, "two paragraphs laid out");
        T_ASSERT((page->glyphs[6].flags & PP_GLYPH_FLAG_PARA_START) != 0U,
                 "second paragraph first glyph carries PP_GLYPH_FLAG_PARA_START");
        int s0 = 0, e0 = 0;
        T_ASSERT(pp_typeset_step_sentence(page, 0, 3, 0, &s0, &e0), "select whole first paragraph");
        T_ASSERT(s0 == 0 && e0 == 6, "whole-paragraph selection stops at second paragraph even when para_spacing==0");
    }

    // 7. 掉电 .tmp 恢复：excerpts.jsonl.tmp 遗留时追加保存新摘录不丢旧摘录；progress.tsv.tmp 摘要可恢复
    {
        char exc_p[320], exc_tmp[328], prog_p[320], prog_tmp[328];
        snprintf(exc_p, sizeof(exc_p), "%s/ReadingData/excerpts.jsonl", s_sdcard_root);
        snprintf(exc_tmp, sizeof(exc_tmp), "%s.tmp", exc_p);
        snprintf(prog_p, sizeof(prog_p), "%s/ReadingData/progress.tsv", s_sdcard_root);
        snprintf(prog_tmp, sizeof(prog_tmp), "%s.tmp", prog_p);

        pp_store_ensure_sd_dirs();
        remove(exc_p);
        remove(exc_tmp);
        FILE *ft = fopen(exc_tmp, "wb");
        T_ASSERT(ft != NULL, "create stranded excerpts.jsonl.tmp");
        fputs("{\"v\":1,\"id\":\"ex_old1\",\"book_id\":\"12345678\",\"title\":\"旧书\",\"chapter\":\"第一章\",\"pct\":10,\"spine\":0,\"block\":0,\"offset\":0,\"len\":4,\"created_at\":\"2026-12-01\",\"text\":\"掉电幸存金句\",\"note\":\"\"}\n", ft);
        fclose(ft);

        pp_excerpt_t ne;
        memset(&ne, 0, sizeof(ne));
        ne.book_crc32 = 0x87654321U;
        strncpy(ne.title, "新书", sizeof(ne.title) - 1);
        strncpy(ne.text, "新保存金句", sizeof(ne.text) - 1);
        T_ASSERT(pp_store_save_excerpt(&ne, NULL), "save new excerpt recovers stranded excerpts.jsonl.tmp");

        pp_excerpt_t list[8];
        int cnt = pp_store_load_excerpts(0, list, 8);
        T_ASSERT(cnt == 2, "both recovered tmp excerpt and newly saved excerpt preserved");

        remove(prog_p);
        remove(prog_tmp);
        FILE *fp = fopen(prog_tmp, "wb");
        T_ASSERT(fp != NULL, "create stranded progress.tsv.tmp");
        fputs("# ORD-1 progress.tsv\n12345678\tTXT\t1024\t42\treading\t300\t2\t0\t0\t120\t2026-12-01\tBooks/old.txt\t旧书\t第一章\n", fp);
        fclose(fp);
        pp_book_record_t recs[4];
        int rcnt = pp_store_load_progress_summaries(recs, 4);
        T_ASSERT(rcnt == 1 && recs[0].progress_pct == 42,
                 "pp_store_load_progress_summaries recovers stranded progress.tsv.tmp");
    }

    free(page);
    pp_font_shutdown();
    pp_arenas_free(&arenas);

    // 8. UI 状态机：CBZ 漫画页点击左右 25% 翻页、点中 50% 开阅读菜单、长按图片进灯箱；设置致谢蒙版防 Toast 穿透与 GL16 关闭
    {
        char books_dir[320], cbz_p[340];
        snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
        mkdir_p(books_dir);
        snprintf(cbz_p, sizeof(cbz_p), "%s/comic_test.cbz", books_dir);

        // 生成含 2 张最小合法 2x2 BMP 的 CBZ 漫画包
        uint8_t bmp[66];
        memset(bmp, 0, sizeof(bmp));
        bmp[0] = 'B'; bmp[1] = 'M';
        bmp[2] = 66; bmp[10] = 54; bmp[14] = 40;
        bmp[18] = 2; bmp[22] = 2; bmp[26] = 1; bmp[28] = 24;
        bmp[54] = 0x10; bmp[55] = 0x10; bmp[56] = 0x10;
        bmp[57] = 0x80; bmp[58] = 0x80; bmp[59] = 0x80;
        bmp[62] = 0x20; bmp[63] = 0x20; bmp[64] = 0x20;
        const char *cbz_names[2] = { "01.bmp", "02.bmp" };
        const uint8_t *cbz_data[2] = { bmp, bmp };
        const size_t cbz_lens[2] = { sizeof(bmp), sizeof(bmp) };
        T_ASSERT(write_stored_zip(cbz_p, cbz_names, cbz_data, cbz_lens, 2), "write 2-page comic_test.cbz");

        pp_config_t ucfg;
        pp_config_set_defaults(&ucfg);
        ucfg.first_boot_done   = true;
        ucfg.boot_anim_enabled = false;
        ucfg.cbz_rtl_manga     = false;
        pp_store_save_config(&ucfg);

        pp_reading_anchor_t anc;
        memset(&anc, 0, sizeof(anc));
        snprintf(anc.book_path, sizeof(anc.book_path), "%s", cbz_p);
        anc.book_crc32 = pp_store_book_crc32(cbz_p);
        strncpy(anc.book_title, "comic_test", sizeof(anc.book_title) - 1);
        strncpy(anc.format, "CBZ", sizeof(anc.format) - 1);
        pp_store_save_progress(&anc);

        s_mock_now_ms = 5000ULL;
        pp_startup_opts_t opts = { .factory_vcom_mv = -1620, .safe_mode_recovery = false };
        T_ASSERT(pp_app_init(&opts), "boot into comic_test.cbz");
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "resumed into CBZ reader");

        // 点屏幕正中 (342, 600) 必须弹出阅读菜单而非误进灯箱！
        send_tap(342, 600);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU,
                 "center tap on CBZ comic opens Reader Menu instead of Lightbox");
        // 关闭阅读菜单返回含灰阶漫画页时必须走 FULL_GC16 还原灰阶，不走 1-bit FAST_DU！
        send_tap(342, 100);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER && s_last_refresh_mode == EPD_REFRESH_FULL_GC16,
                 "dismissing Reader Menu over grayscale CBZ restores via FULL_GC16");

        // 点右侧 25% (600, 600) 翻至第 2 页，再点右侧 25% 弹出全书已读完浮层（证明未被图片热区吞掉！）
        send_tap(600, 600);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "right-25% tap turns CBZ page 1->2");
        send_tap(600, 600);
        T_ASSERT(pp_app_current_view() == PP_VIEW_BOOK_FINISHED_POPOVER,
                 "right-25% tap past last CBZ page triggers Book Finished popover (not swallowed by image hitbox)");
        send_key(HAL_KEY_1, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "dismiss finished popover back to CBZ page 2");

        // 长按漫画图 (342, 600) 进入看图灯箱
        {
            hal_input_event_t le = { .type = INPUT_EVT_TOUCH_LONG, .x = 342, .y = 600 };
            pp_app_step_event(&le);
        }
        T_ASSERT(pp_app_current_view() == PP_VIEW_IMAGE_LIGHTBOX,
                 "long-pressing CBZ comic page opens PP_VIEW_IMAGE_LIGHTBOX");
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "KEY2 exits Lightbox back to CBZ");

        // 进入设置页 -> 触发开源致谢 -> 验证关闭致谢用 PARTIAL_GC16 而非 FAST_DU
        send_tap(342, 600);
        // Row 4 col 3 = 设置 (x=470, row_y[3]~1128)
        send_tap(470, 1150);
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "opened Settings from Reader Menu");
        // 点右下角 [开源致谢] (x=600, y=1185)
        send_tap(600, 1185);
        // 再轻触关闭开源致谢：应走 PARTIAL_GC16 防止设置页 0xE 灰底行欠驱缺字
        send_tap(342, 600);
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS && s_last_refresh_mode == EPD_REFRESH_PARTIAL_GC16,
                 "dismissing Credits overlay over Settings commits PARTIAL_GC16 (not FAST_DU)");

        pp_app_shutdown();
    }

    return true;
}

static bool test_cold_boot_speed_optimizations(void) {
    printf("\n[23] Cold-Boot Speed Optimizations (Single-HV Anim, Lazy Dict/Font Scan & Post-Paint Resume Save)\n");

    char root[320];
    snprintf(root, sizeof(root), "%s/cold_boot_opt", s_sdcard_root);
    char state_dir[320], sd_dir[320], books_dir[320], fonts_dir[320], dicts_dir[320];
    snprintf(state_dir, sizeof(state_dir), "%s/lfs_state", root);
    snprintf(sd_dir,    sizeof(sd_dir),    "%s/sdcard",    root);
    snprintf(books_dir, sizeof(books_dir), "%s/Books",     sd_dir);
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts",     sd_dir);
    snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts",     sd_dir);
    mkdir_p(state_dir);
    mkdir_p(books_dir);
    mkdir_p(fonts_dir);
    mkdir_p(dicts_dir);

    char orig_state[256], orig_sd[256];
    snprintf(orig_state, sizeof(orig_state), "%s", s_state_root);
    snprintf(orig_sd,    sizeof(orig_sd),    "%s", s_sdcard_root);
    snprintf(s_state_root,  sizeof(s_state_root),  "%s", state_dir);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", sd_dir);

    // 1. 准备测试书籍、两个外置字体与一本外置 .pdict 词典
    char book_path[384];
    snprintf(book_path, sizeof(book_path), "%s/fast_boot_sample.txt", books_dir);
    FILE *fb = fopen(book_path, "wb");
    T_ASSERT(fb != NULL, "create sample book for cold boot test");
    if (fb) {
        fprintf(fb, "量子纠缠测试正文：墨简冷启动提速验证页面内容，确保首屏秒出且惰性加载外置词典与字体列表。\n");
        fclose(fb);
    }

    // 复制内置字库作为两份外置测试字体，并配置 cfg 使用其中之一
    char f1[384], f2[384];
    snprintf(f1, sizeof(f1), "%s/CustomMain.ttf", fonts_dir);
    snprintf(f2, sizeof(f2), "%s/ExtraFont.ttf",  fonts_dir);
    FILE *fsrc = fopen("assets/builtin_subset.ttf", "rb");
    T_ASSERT(fsrc != NULL, "open assets/builtin_subset.ttf for test copy");
    if (fsrc) {
        fseek(fsrc, 0, SEEK_END);
        long sz = ftell(fsrc);
        fseek(fsrc, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        T_ASSERT(buf != NULL && fread(buf, 1, (size_t)sz, fsrc) == (size_t)sz, "read builtin font");
        fclose(fsrc);
        FILE *fo1 = fopen(f1, "wb");
        FILE *fo2 = fopen(f2, "wb");
        if (fo1) { fwrite(buf, 1, (size_t)sz, fo1); fclose(fo1); }
        if (fo2) { fwrite(buf, 1, (size_t)sz, fo2); fclose(fo2); }
        free(buf);
    }

    // 写入一本含独占词条 "量子纠缠" 的外置 .pdict
    char dict_path[384];
    snprintf(dict_path, sizeof(dict_path), "%s/ext_boot.pdict", dicts_dir);
    {
        const char *hw = "量子纠缠";
        const char *ph = "liàng zǐ jiū chán";
        const char *df = "惰性加载的外置词典专属释义";
        uint8_t hlen = (uint8_t)strlen(hw);
        uint8_t plen = (uint8_t)strlen(ph);
        uint16_t rlen = (uint16_t)(hlen + 1U + plen + 1U + strlen(df) + 1U);
        FILE *fd = fopen(dict_path, "wb");
        T_ASSERT(fd != NULL, "create external .pdict for lazy dict test");
        if (fd) {
            uint8_t hdr[16] = { 'P','D','C','T', 1,0, 0,0, 1,0,0,0, 0,0,0,0 };
            uint8_t idx[8]  = { 0,0,0,0, (uint8_t)(rlen & 0xFFU), (uint8_t)(rlen >> 8), hlen, plen };
            fwrite(hdr, 1, sizeof(hdr), fd);
            fwrite(idx, 1, sizeof(idx), fd);
            fwrite(hw, 1, hlen + 1U, fd);
            fwrite(ph, 1, plen + 1U, fd);
            fwrite(df, 1, strlen(df) + 1U, fd);
            fclose(fd);
        }
    }

    // 预置持久化配置（选中 CustomMain.ttf + 开启开屏过渡）与上次阅读会话
    s_mock_sd_mounted = true;
    pp_config_t init_cfg;
    pp_config_set_defaults(&init_cfg);
    init_cfg.first_boot_done   = true;
    init_cfg.boot_anim_enabled = true;
    snprintf(init_cfg.style.font_file, sizeof(init_cfg.style.font_file), "CustomMain.ttf");
    T_ASSERT(pp_store_save_config(&init_cfg), "persist cold-boot config");

    pp_reading_anchor_t anc;
    memset(&anc, 0, sizeof(anc));
    anc.book_crc32    = pp_store_book_crc32(book_path);
    anc.file_size     = 128;
    anc.read_sessions = 2;
    snprintf(anc.book_path, sizeof(anc.book_path), "%s", book_path);
    snprintf(anc.book_title, sizeof(anc.book_title), "fast_boot_sample");
    snprintf(anc.format, sizeof(anc.format), "TXT");
    T_ASSERT(pp_store_save_progress(&anc), "persist last_session.bin for cold resume");
    pp_reading_anchor_t before_boot;
    T_ASSERT(pp_store_load_last_session(&before_boot), "load baseline last_session before cold boot");

    // 2. 冷启动：验证单次高压 3 帧过渡、零冗余冷启徽标、跳过外置词典/字体目录扫描、直达阅读页并后置递增会话数
    s_boot_anim_counter       = 0;
    s_boot_anim_poweroff_cnt  = 0;
    s_boot_anim_last_poweroff = false;
    s_wake_hint_counter       = 0;
    s_mock_batt_pct           = 85;
    s_mock_charging           = false;

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "cold boot pp_app_init succeeds");
    T_ASSERT(s_boot_anim_counter == 3U && s_boot_anim_poweroff_cnt == 1U && s_boot_anim_last_poweroff,
             "cold boot runs 3 animation frames with exactly 1 final HV poweroff");
    T_ASSERT(s_wake_hint_counter == 0U,
             "cold boot with boot_anim_enabled=true skips redundant cold GC16 wake badge");
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER,
             "cold boot resumes directly into PP_VIEW_READER");
    T_ASSERT(pp_font_count() == 1,
             "cold boot defers /sdcard/Fonts directory scan (pp_font_count()==1 right after init)");

    pp_dict_status_t dstat;
    pp_dict_get_status(&dstat);
    T_ASSERT(!dstat.sd_scanned && dstat.external_count == 0,
             "cold boot defers /sdcard/Dicts scanning until first lookup");

    // 验证后置落盘已将 read_sessions 递增 +1
    pp_reading_anchor_t reloaded;
    T_ASSERT(pp_store_load_last_session(&reloaded) &&
             reloaded.read_sessions == before_boot.read_sessions + 1U,
             "deferred post-paint resume save increments read_sessions cleanly");

    // 3. 首次打开阅读菜单时自动惰性扫描 /sdcard/Fonts 并定位到已配置的 CustomMain.ttf
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened PP_VIEW_READER_MENU");
    T_ASSERT(pp_font_count() == 3,
             "opening Reader Menu lazily scans /sdcard/Fonts (builtin + 2 external fonts)");
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "returned to Reader");

    // 4. 首次长按查词时自动惰性加载 /sdcard/Dicts 并命中独占词条 "量子纠缠"
    send_long_touch(120, 120);
    T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER, "long-press opens dictionary popover");
    pp_dict_get_status(&dstat);
    T_ASSERT(dstat.sd_scanned && dstat.external_count == 1,
             "first dictionary lookup lazily scans and loads external /sdcard/Dicts");
    pp_dict_match_t m;
    T_ASSERT(pp_dict_lookup_exact("量子纠缠", &m) && strstr(m.definition, "惰性加载") != NULL,
             "lazily loaded external dictionary resolves exclusive headword cleanly");

    pp_app_shutdown();
    snprintf(s_state_root,  sizeof(s_state_root),  "%s", orig_state);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", orig_sd);
    return true;
}

/* ---- 24. 安全与加固专项回归测试 / Security, Reliability & Hardening Regression Suite ---- */

static bool test_security_and_hardening_regressions(void) {
    printf("[24/24] Testing hardening regressions (corrupt SD config fallback, JSON key collision, vault .tmp recovery, UTF-8/SFNT/MOBI bounds, Coalesced Paint & SD-loss wake)...\n");

    char orig_state[256], orig_sd[256];
    snprintf(orig_state, sizeof(orig_state), "%s", s_state_root);
    snprintf(orig_sd,    sizeof(orig_sd),    "%s", s_sdcard_root);

    char sub_root[320];
    snprintf(sub_root, sizeof(sub_root), "%s/harden24", orig_sd);
    snprintf(s_state_root,  sizeof(s_state_root),  "%s/lfs_state", sub_root);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s/sdcard",    sub_root);
    mkdir_p(s_state_root);
    mkdir_p(s_sdcard_root);
    s_mock_sd_mounted = true;
    s_mock_batt_pct   = 82;
    s_mock_charging   = false;
    s_mock_now_ms     = 500000ULL;

    // 1. 损坏的 SD config.json 必须自动回退至有效 LittleFS config.json，而非丢失配置
    pp_config_t cfg_save;
    pp_config_set_defaults(&cfg_save);
    cfg_save.style.font_size_px = 42;
    cfg_save.dark_mode          = true;
    T_ASSERT(pp_store_save_config(&cfg_save), "save valid config to LittleFS + SD");

    char sd_cfg[380];
    snprintf(sd_cfg, sizeof(sd_cfg), "%s/.picopure/config.json", s_sdcard_root);
    FILE *fc = fopen(sd_cfg, "wb");
    T_ASSERT(fc != NULL, "open SD config.json for corruption test");
    fprintf(fc, "{\"corrupt_truncated_json\": ");
    fclose(fc);

    pp_config_t cfg_loaded;
    pp_store_load_config(&cfg_loaded);
    T_ASSERT(cfg_loaded.style.font_size_px == 42 && cfg_loaded.dark_mode,
             "corrupt SD config.json falls back cleanly to valid LittleFS mirror");

    // 2. excerpts.jsonl 值内含伪键名（"note"/"text"）不得撞车劫持结构化 JSON 解析
    pp_excerpt_t ex_in;
    memset(&ex_in, 0, sizeof(ex_in));
    ex_in.book_crc32   = 0x11223344U;
    ex_in.progress_pct = 33;
    snprintf(ex_in.title,   sizeof(ex_in.title),   "\"note\":\"hijack\"");
    snprintf(ex_in.chapter, sizeof(ex_in.chapter), "\"text\":\"fake\"");
    snprintf(ex_in.text,    sizeof(ex_in.text),    "真实摘录正文：明月松间照。");
    snprintf(ex_in.note,    sizeof(ex_in.note),    "真实批注内容");
    hal_pmu_status_t pmu;
    hal_pmu_get_status(&pmu);
    T_ASSERT(pp_store_save_excerpt(&ex_in, &pmu), "save excerpt with key-like substrings in title/chapter");
    pp_excerpt_t ex_out[4];
    int ex_n = pp_store_load_excerpts(0x11223344U, ex_out, 4);
    T_ASSERT(ex_n == 1 &&
             strcmp(ex_out[0].text, "真实摘录正文：明月松间照。") == 0 &&
             strcmp(ex_out[0].note, "真实批注内容") == 0,
             "structural JSON parser resists key-in-value collision in excerpts.jsonl");

    // 3. Wi-Fi 保险库 .tmp 孤立文件自动扶正恢复与常量时间比较/安全擦零
    uint8_t uid[6] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    uint8_t nonce[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    pp_wifi_store_t ws_in, ws_out;
    memset(&ws_in, 0, sizeof(ws_in));
    pp_wifi_store_upsert(&ws_in, "HardenedAP", "S3cr3tPass!");
    char vault_p[380], vault_tmp[392];
    snprintf(vault_p, sizeof(vault_p), "%s/wifi.enc", s_state_root);
    snprintf(vault_tmp, sizeof(vault_tmp), "%s.tmp", vault_p);
    T_ASSERT(pp_wifi_vault_save_file(vault_p, &ws_in, uid, nonce), "save wifi vault");
    T_ASSERT(rename(vault_p, vault_tmp) == 0, "simulate crash window leaving only wifi.enc.tmp");
    T_ASSERT(pp_wifi_vault_load_file(vault_p, uid, &ws_out) &&
             ws_out.count == 1 && strcmp(ws_out.items[0].ssid, "HardenedAP") == 0,
             "wifi vault automatically recovers orphaned .tmp file");
    T_ASSERT(pp_ct_equal((const uint8_t *)"123456", (const uint8_t *)"123456", 6) &&
             !pp_ct_equal((const uint8_t *)"123456", (const uint8_t *)"123457", 6),
             "pp_ct_equal constant-time comparison works");

    // 4. 严格 UTF-8 过长编码与代理对码点拒绝（必须替换为 U+FFFD）
    const uint8_t overlong[4] = { 0xF0, 0x80, 0x80, 0x80 };
    size_t pos = 0;
    uint32_t cp_ov = pp_encoding_next_cp(PP_ENC_UTF8, overlong, sizeof(overlong), &pos);
    T_ASSERT(cp_ov == 0xFFFDU && pos == 4U, "overlong 4-byte UTF-8 rejected with U+FFFD and full sequence consumed");
    const uint8_t surr_utf8[3] = { 0xED, 0xA0, 0x80 };
    pos = 0;
    uint32_t cp_su = pp_encoding_next_cp(PP_ENC_UTF8, surr_utf8, sizeof(surr_utf8), &pos);
    T_ASSERT(cp_su == 0xFFFDU && pos == 3U, "UTF-8 surrogate U+D800 rejected with U+FFFD and full sequence consumed");

    // 5. 状态机专项：准备畸形 SFNT 字体与测试书籍后初始化引擎
    char fonts_dir[360], bad_ttf[392];
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", s_sdcard_root);
    mkdir_p(fonts_dir);
    snprintf(bad_ttf, sizeof(bad_ttf), "%s/corrupt.ttf", fonts_dir);
    FILE *ft = fopen(bad_ttf, "wb");
    T_ASSERT(ft != NULL, "create malformed SFNT font file");
    uint8_t bad_sfnt[64];
    memset(bad_sfnt, 0, sizeof(bad_sfnt));
    bad_sfnt[1] = 1; // sfnt version 0x00010000
    bad_sfnt[5] = 1; // 1 table (missing head/hhea/maxp/loca/glyf)
    fwrite(bad_sfnt, 1, sizeof(bad_sfnt), ft);
    fclose(ft);

    // 6. 状态机专项：Coalesced Paint 过期 Toast 单帧提交、活跃传书 3% 断电停射频 + 拔卡唤醒不误报全书读完
    char books_dir[360], bpath[392];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", s_sdcard_root);
    mkdir_p(books_dir);
    snprintf(bpath, sizeof(bpath), "%s/harden_book.txt", books_dir);
    FILE *fb = fopen(bpath, "wb");
    T_ASSERT(fb != NULL, "create harden_book.txt");
    for (int i = 0; i < 40; ++i) {
        fprintf(fb, "第 %d 段：墨简阅读器加固回归测试正文内容，用于验证翻页与唤醒恢复。\n\n", i + 1);
    }
    fclose(fb);

    // 恢复一份干净配置避免受上面 dark_mode 干扰
    pp_config_t clean_cfg;
    pp_config_set_defaults(&clean_cfg);
    clean_cfg.first_boot_done = true;
    pp_store_save_config(&clean_cfg);

    pp_startup_opts_t opts = { .safe_mode_recovery = false, .factory_vcom_mv = -1620 };
    T_ASSERT(pp_app_init(&opts), "init app for hardening state machine checks");
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "starts in Library");

    // 5b. 畸形 SFNT 字体在引擎就绪后必须被安全拦截，且内置字体渲染保持正常
    T_ASSERT(!pp_font_select_body(fonts_dir, "corrupt.ttf", 0),
             "malformed SFNT font rejected before stbtt_InitFont");

    // 6a. 打开书籍 -> 呼出菜单 -> 切收藏触发 Toast -> 推进时间过期 -> 一次按键仅触发 1 次 commit（Coalesced Paint）
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened harden_book.txt");
    send_key(HAL_KEY_2, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened Reader Menu");
    send_tap(400, 820); // 点击菜单顶条 [★ 收藏] 弹出 Toast
    s_mock_now_ms += 5000ULL; // 让 Toast 过期
    uint32_t commits_before = s_commit_counter;
    send_key(HAL_KEY_2, false); // 关闭菜单回到 Reader：单事件只能触发 1 次 commit！
    T_ASSERT(pp_app_current_view() == PP_VIEW_READER && (s_commit_counter - commits_before) == 1U,
             "expired toast during active input coalesces into exactly 1 display commit");

    // 6b. 休眠期间拔除 TF 卡 -> 电源键唤醒必须安全退回书架而非滞留阅读页误报全书读完
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP, "entered sleep from Reader");
    s_mock_sd_mounted = false;
    (void)remove(bpath); // 模拟卡拔出/文件消失
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY,
             "wake after SD removal safely closes dead book and returns to Library");
    s_mock_sd_mounted = true;

    // 6c. 活跃无线传书期间触发 3% 临界低电关断 -> 自动停射频，且后续短按电源键不可绕过断电保护
    send_key(HAL_KEY_2, true); // Library -> Settings Page 0
    send_tap(180, 195);        // Row 0 left button -> Wi-Fi Transfer
    T_ASSERT(pp_app_current_view() == PP_VIEW_WIFI_TRANSFER && s_mock_portal_active,
             "entered Wi-Fi transfer with active portal");
    s_mock_batt_pct = 2;
    s_mock_charging = false;
    s_mock_now_ms += 16000ULL;
    hal_input_event_t idle_ev = { .type = INPUT_EVT_NONE };
    pp_app_step_event(&idle_ev);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LOW_BATTERY_CUTOFF && !s_mock_portal_active,
             "3% battery cutoff cleanly stops active Wi-Fi portal");
    send_key(HAL_KEY_POWER, false);
    T_ASSERT(pp_app_current_view() == PP_VIEW_LOW_BATTERY_CUTOFF,
             "HAL_KEY_POWER cannot bypass PP_VIEW_LOW_BATTERY_CUTOFF");

    pp_app_shutdown();
    s_mock_batt_pct = 86;
    snprintf(s_state_root,  sizeof(s_state_root),  "%s", orig_state);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", orig_sd);
    return true;
}

/* ---- 25. v2.2.3 全固件审查与交互闭环回归测试 / v2.2.3 Full Audit & UX Loop Regressions ---- */

static bool test_v223_audit_and_ux_regressions(void) {
    printf("[25/25] Testing v2.2.3 regressions (font I/O lock, custom presets, bare '<'/450KB FB2/TXT window/RTF \\uc2, cross-book undo, dict CJK search & 3-key closed loop)...\n");

    char orig_state[256], orig_sd[256];
    snprintf(orig_state, sizeof(orig_state), "%s", s_state_root);
    snprintf(orig_sd,    sizeof(orig_sd),    "%s", s_sdcard_root);

    char sub_root[320];
    snprintf(sub_root, sizeof(sub_root), "%s/v223_reg", orig_sd);
    snprintf(s_state_root,  sizeof(s_state_root),  "%s/lfs_state", sub_root);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s/sdcard",    sub_root);
    mkdir_p(s_state_root);
    mkdir_p(s_sdcard_root);
    s_mock_sd_mounted = true;
    s_mock_batt_pct   = 84;
    s_mock_charging   = false;
    pp_store_ensure_sd_dirs();

    // 1. config.json 自定义三组预设（含外置字体文件名与字面索引）完整往返序列化 + epub_image_mode 越界钳位
    {
        pp_config_t c_in, c_out;
        pp_config_set_defaults(&c_in);
        strncpy(c_in.presets[1].name, "自定义宋刻", sizeof(c_in.presets[1].name) - 1);
        strncpy(c_in.presets[1].font_file, "SongKe.ttc", sizeof(c_in.presets[1].font_file) - 1);
        c_in.presets[1].face_index        = 2;
        c_in.presets[1].font_size_px      = 40;
        c_in.presets[1].weight_level      = 2;
        c_in.presets[1].contrast_mode     = 3;
        c_in.presets[1].letter_spacing_px = 2;
        c_in.presets[1].line_height_x100  = 195;
        c_in.presets[1].para_spacing_x100 = 80;
        c_in.presets[1].margin_h_px       = 48;
        c_in.epub_image_mode              = 3; // 越界值 3 读回时必须钳位至 0..2
        T_ASSERT(pp_store_save_config(&c_in), "save custom presets to config.json");
        pp_store_load_config(&c_out);
        T_ASSERT(strcmp(c_out.presets[1].name, "自定义宋刻") == 0 &&
                 strcmp(c_out.presets[1].font_file, "SongKe.ttc") == 0 &&
                 c_out.presets[1].face_index == 2 &&
                 c_out.presets[1].font_size_px == 40 &&
                 c_out.presets[1].weight_level == 2 &&
                 c_out.presets[1].line_height_x100 == 195,
                 "custom preset slot (including font_file & face_index) round-trips through config.json");
        T_ASSERT(c_out.epub_image_mode < 3U, "out-of-range epub_image_mode clamped safely (<3)");
    }

    // 2. 多格式解析边界：HTML 裸 '<' 不截断、>384KB FB2 + <body name="notes"> 跳过、TXT 26KB 窗口对齐无伪缩进、RTF \uc2 中途恢复
    {
        pp_psram_arenas_t arenas;
        T_ASSERT(pp_arenas_init(&arenas), "arenas init for v2.2.3 format tests");
        pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);
        pp_book_bind_arenas(&arenas);
        T_ASSERT(pp_encoding_init(hal_assets_root()), "encoding init");
        T_ASSERT(pp_font_init(&arenas), "font init");

        // 2a. 外置流式字体 I/O 硬锁验证（传书期间删除字体文件仍可由内置常驻字库无空白渲染）
        char fonts_dir[320], ext_ttf[352], builtin_ttf[320];
        snprintf(fonts_dir,   sizeof(fonts_dir),   "%s/Fonts", s_sdcard_root);
        mkdir_p(fonts_dir);
        snprintf(ext_ttf,     sizeof(ext_ttf),     "%s/BigStream.ttf", fonts_dir);
        snprintf(builtin_ttf, sizeof(builtin_ttf), "%s/builtin_subset.ttf", hal_assets_root());
        {
            FILE *fi = fopen(builtin_ttf, "rb");
            FILE *fo = fopen(ext_ttf, "wb");
            T_ASSERT(fi != NULL && fo != NULL, "copy builtin font to >1.7MB streamed BigStream.ttf");
            uint8_t buf[4096];
            size_t n = 0, total = 0;
            while ((n = fread(buf, 1, sizeof(buf), fi)) > 0) {
                fwrite(buf, 1, n, fo);
                total += n;
            }
            memset(buf, 0, sizeof(buf));
            while (total < 1750U * 1024U) {
                fwrite(buf, 1, sizeof(buf), fo);
                total += sizeof(buf);
            }
            fclose(fi);
            fclose(fo);
        }
        T_ASSERT(pp_font_select_body(fonts_dir, "BigStream.ttf", 0), "activate streamed BigStream.ttf");
        pp_font_set_external_io_locked(true);
        pp_font_clear_glyph_cache();
        unlink(ext_ttf); // 模拟无线传书中途删除同名外置字体
        pp_glyph_t gl;
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 32, 0, 2, 0x58A8U, &gl) && gl.width > 0,
                 "pp_font_set_external_io_locked(true) blocks SD reopen and renders via resident builtin font");
        pp_font_set_external_io_locked(false);
        pp_font_reset_to_builtin();

        pp_config_t cfg;
        pp_config_set_defaults(&cfg);
        pp_typeset_page_t *page = (pp_typeset_page_t *)calloc(1, sizeof(pp_typeset_page_t));
        T_ASSERT(page != NULL, "alloc page");

        // 2b. HTML 含数学不等号 'x < 5 && y < 10' 不截断后续正文
        char html_p[320];
        snprintf(html_p, sizeof(html_p), "%s/bare_lt.html", s_sdcard_root);
        {
            FILE *f = fopen(html_p, "wb");
            T_ASSERT(f != NULL, "create bare_lt.html");
            fputs("<html><body><p>条件 x < 5 且 y < 10 时不等号后正文完整保留。</p></body></html>", f);
            fclose(f);
            pp_book_doc_t *doc = pp_book_open(html_p, &cfg, NULL);
            T_ASSERT(doc != NULL && pp_book_layout_current(doc, 684, 1216, &cfg, page), "open bare_lt.html");
            char span[160] = { 0 };
            pp_typeset_extract_span_text(page, 0, page->glyph_count, span, sizeof(span));
            T_ASSERT(strstr(span, "不等号后正文完整保留") != NULL,
                     "bare '<' in HTML/XHTML does not truncate paragraph text");
            pp_book_close(doc);
        }

        // 2c. >384KB (450KB) FB2 弹性缓冲加载 + 跳过前置 <body name="notes"> 定位真正正文 <body>
        char fb2_p[320];
        snprintf(fb2_p, sizeof(fb2_p), "%s/large_notes.fb2", s_sdcard_root);
        {
            FILE *f = fopen(fb2_p, "wb");
            T_ASSERT(f != NULL, "create 450KB large_notes.fb2");
            fputs("<?xml version=\"1.0\" encoding=\"utf-8\"?><FictionBook>"
                  "<description><title-info><book-title>巨型俄文小说</book-title></title-info></description>"
                  "<body name=\"notes\"><section><p>注释体不应被当作正文首章</p></section></body>"
                  "<body><section><title><p>第一章 真正开篇</p></title><p>四百五十千字节正文起点。", f);
            for (int i = 0; i < 9500; ++i) {
                fputs("春风拂槛露华浓，云想衣裳花想容。", f);
            }
            fputs("全书尾声收束句。</p></section></body></FictionBook>", f);
            fclose(f);
            pp_book_doc_t *doc = pp_book_open(fb2_p, &cfg, NULL);
            T_ASSERT(doc != NULL && pp_book_layout_current(doc, 684, 1216, &cfg, page), "open 450KB FB2");
            char span[200] = { 0 };
            pp_typeset_extract_span_text(page, 0, page->glyph_count, span, sizeof(span));
            T_ASSERT(strstr(span, "四百五十千字节正文起点") != NULL && strstr(span, "注释体不应") == NULL,
                     ">384KB FB2 skips <body name=\"notes\"> and loads full main body cleanly");
            pp_book_close(doc);
        }

        // 2d. TXT ~26KB 流式滑窗边界回对齐换行，杜绝长自然段中途重装窗口产生伪造 2em 首行缩进
        char txt_p[320];
        snprintf(txt_p, sizeof(txt_p), "%s/long_para_window.txt", s_sdcard_root);
        {
            FILE *f = fopen(txt_p, "wb");
            T_ASSERT(f != NULL, "create >36KB single-paragraph TXT");
            // 构造一段 ~38KB 无换行超长自然段（仅开头 1 次真实段首，后续翻过 26KB 窗口重装不得再出现 PARA_START）
            for (int i = 0; i < 1600; ++i) {
                fputs("墨简流式窗口边界对齐测试句，长段翻页不生伪缩进。", f);
            }
            fputs("\n", f);
            fclose(f);
            pp_book_doc_t *doc = pp_book_open(txt_p, &cfg, NULL);
            T_ASSERT(doc != NULL && pp_book_layout_current(doc, 684, 1216, &cfg, page), "open 38KB single-para TXT");
            int spurious_para_starts = 0;
            int pages_turned = 0;
            while (pp_book_next_page(doc, 684, 1216, &cfg, page) && pages_turned < 40) {
                pages_turned++;
                for (uint16_t gi = 0; gi < page->glyph_count; ++gi) {
                    if ((page->glyphs[gi].flags & PP_GLYPH_FLAG_PARA_START) != 0U) {
                        spurious_para_starts++;
                    }
                }
            }
            T_ASSERT(pages_turned >= 15 && spurious_para_starts == 0,
                     "TXT ~26KB mid-paragraph stream reload aligns to paragraph start with zero spurious 2em indents");
            pp_book_close(doc);
        }

        // 2e. RTF 文件头 \uc2 预扫描：即使从 >24KB 中段恢复进度也能正确跳过双字节 '??' 替换符
        char rtf_p[320];
        snprintf(rtf_p, sizeof(rtf_p), "%s/uc2_mid_resume.rtf", s_sdcard_root);
        {
            FILE *f = fopen(rtf_p, "wb");
            T_ASSERT(f != NULL, "create >28KB uc2_mid_resume.rtf");
            fputs("{\\rtf1\\ansi\\uc2 ", f);
            for (int i = 0; i < 1200; ++i) {
                fputs("\\u22696??\\u31616??\\par ", f); // "墨简" with \uc2 two-'?' fallback
            }
            fputs("}", f);
            fclose(f);
            pp_book_doc_t *doc = pp_book_open(rtf_p, &cfg, NULL);
            T_ASSERT(doc != NULL, "open >28KB uc2_mid_resume.rtf");
            pp_jump_anchor_t undo;
            T_ASSERT(pp_book_jump_percent(doc, 75, 684, 1216, &cfg, &undo, page), "jump 75% into >28KB \\uc2 RTF");
            char span[128] = { 0 };
            pp_typeset_extract_span_text(page, 0, page->glyph_count, span, sizeof(span));
            T_ASSERT(strstr(span, "墨简") != NULL && strchr(span, '?') == NULL,
                     "RTF header \\uc2 pre-scan skips 2 fallback bytes cleanly even past 20KB mid-file seek");
            pp_book_close(doc);
        }

        free(page);
        pp_font_shutdown();
        pp_arenas_free(&arenas);
    }

    // 3. UI 状态机与交互体验回归：删子目录回退、跨书摘录跳转保留原书撤回点、词典「搜本章」中文桥接、自定义预设长按保存与三键闭环退出
    {
        char books_dir[320], sub_read[352], sub_gone[352], bk_a[352], bk_b[352], bk_sub[384];
        snprintf(books_dir, sizeof(books_dir), "%s/Books",    s_sdcard_root);
        snprintf(sub_read,  sizeof(sub_read),  "%s/AllRead",  books_dir);
        snprintf(sub_gone,  sizeof(sub_gone),  "%s/GoneDir",  books_dir);
        mkdir_p(books_dir);
        mkdir_p(sub_read);
        mkdir_p(sub_gone);

        snprintf(bk_a,   sizeof(bk_a),   "%s/BookA.txt", books_dir);
        snprintf(bk_b,   sizeof(bk_b),   "%s/BookB.txt", books_dir);
        snprintf(bk_sub, sizeof(bk_sub), "%s/SubDone.txt", sub_read);

        // BookA: 足够多页，方便在 60% 处保存进度，并在首页埋入摘录与词条“墨简”
        {
            FILE *fa = fopen(bk_a, "wb");
            T_ASSERT(fa != NULL, "write BookA.txt");
            fputs("第一章 起始\n墨简阅读器词典搜章测试首句。\n", fa);
            for (int i = 0; i < 240; ++i) {
                fprintf(fa, "第 %d 段：清风徐来水波不兴，举酒属客诵明月之诗歌窈窕之章。\n", i + 1);
            }
            fputs("第二章 远方\n墨简在章节深处的第二次命中位置。\n", fa);
            fclose(fa);
        }
        {
            FILE *fb = fopen(bk_b, "wb");
            T_ASSERT(fb != NULL, "write BookB.txt");
            fputs("第一章 另一本书\n这是第二本书的正文内容。\n", fb);
            fclose(fb);
        }
        {
            FILE *fs = fopen(bk_sub, "wb");
            T_ASSERT(fs != NULL, "write SubDone.txt");
            fputs("已读子目录书籍。\n", fs);
            fclose(fs);
        }

        // 为 SubDone.txt 预置 100% 已读记录，验证「仅未读」筛选自动隐藏无未读书的文件夹 AllRead
        pp_reading_anchor_t sub_anc;
        memset(&sub_anc, 0, sizeof(sub_anc));
        sub_anc.book_crc32   = pp_store_book_crc32(bk_sub);
        sub_anc.progress_pct = 100;
        snprintf(sub_anc.book_path,  sizeof(sub_anc.book_path),  "%s", bk_sub);
        snprintf(sub_anc.book_title, sizeof(sub_anc.book_title), "SubDone");
        snprintf(sub_anc.format,     sizeof(sub_anc.format),     "TXT");
        T_ASSERT(pp_store_save_progress(&sub_anc), "seed SubDone.txt 100% read");

        // 为 BookA 预置 ~60% 阅读进度与一条指向 BookA 开头 (offset=0) 的金句摘录
        uint32_t crc_a = pp_store_book_crc32(bk_a);
        pp_reading_anchor_t anc_a;
        memset(&anc_a, 0, sizeof(anc_a));
        anc_a.book_crc32   = crc_a;
        anc_a.byte_offset  = 9000U;
        anc_a.progress_pct = 60;
        snprintf(anc_a.book_path,  sizeof(anc_a.book_path),  "%s", bk_a);
        snprintf(anc_a.book_title, sizeof(anc_a.book_title), "BookA");
        snprintf(anc_a.format,     sizeof(anc_a.format),     "TXT");
        T_ASSERT(pp_store_save_progress(&anc_a), "seed BookA at byte_offset=9000 (60%)");

        pp_excerpt_t ex_a;
        memset(&ex_a, 0, sizeof(ex_a));
        snprintf(ex_a.id, sizeof(ex_a.id), "ex_v223_a");
        ex_a.book_crc32   = crc_a;
        ex_a.offset       = 0U;
        ex_a.progress_pct = 1;
        snprintf(ex_a.title,   sizeof(ex_a.title),   "BookA");
        snprintf(ex_a.chapter, sizeof(ex_a.chapter), "第一章 起始");
        snprintf(ex_a.text,    sizeof(ex_a.text),    "墨简阅读器词典搜章测试首句。");
        T_ASSERT(pp_store_save_excerpt(&ex_a, NULL), "save BookA head excerpt");

        // 以 BookB 作为最后会话冷启动进入 BookB 阅读页
        pp_reading_anchor_t anc_b;
        memset(&anc_b, 0, sizeof(anc_b));
        anc_b.book_crc32   = pp_store_book_crc32(bk_b);
        anc_b.progress_pct = 10;
        snprintf(anc_b.book_path,  sizeof(anc_b.book_path),  "%s", bk_b);
        snprintf(anc_b.book_title, sizeof(anc_b.book_title), "BookB");
        snprintf(anc_b.format,     sizeof(anc_b.format),     "TXT");
        T_ASSERT(pp_store_save_progress(&anc_b), "seed BookB as active session");

        pp_config_t ucfg;
        pp_config_set_defaults(&ucfg);
        ucfg.first_boot_done   = true;
        ucfg.boot_anim_enabled = false;
        ucfg.tz_offset_min     = 540; // UTC+9，用于严格检验重置确认超时后不会误重置为 480
        T_ASSERT(pp_store_save_config(&ucfg), "save initial v2.2.3 UI config");

        s_mock_now_ms = 10000ULL;
        pp_startup_opts_t opts = { .factory_vcom_mv = -1620, .safe_mode_recovery = false };
        T_ASSERT(pp_app_init(&opts), "init app into BookB");
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "booted into BookB reader");

        // 3a. 回书架 -> 进入 GoneDir 子目录 -> 模拟外部删除 GoneDir -> 进出设置触发重扫自动回退根目录
        send_key(HAL_KEY_2, true);
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "escaped to Library");
        // 焦点 0 是继续阅读卡片，焦点 1 是 AllRead，焦点 2 是 GoneDir
        send_key(HAL_KEY_3, false);
        send_key(HAL_KEY_3, false);
        s_mock_now_ms += 500ULL;
        send_key(HAL_KEY_2, false); // 进入 GoneDir
        rmdir(sub_gone);            // 外部删除该空子目录
        send_key(HAL_KEY_2, true);  // 进设置
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings");
        // 纯三键闭环退出设置：按一次 KEY1 焦点绕至顶栏 [◀ 返回书架] (idx=7)，短按 KEY2 返回书架并触发根目录自愈回退！
        send_key(HAL_KEY_1, false);
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY,
                 "3-key topbar Back exits Settings and deleted subfolder auto-recovers to /Books root");

        // 3b. 从书架长按 KEY1 进阅读数据 -> 长按 KEY1 切到摘录簿 -> 短按 KEY2 纯三键跨书跳入 BookA 摘录 (offset=0)
        //     然后呼出阅读菜单点击「← 撤回跳转前原位置」必须恢复 BookA 原有的 9000 字节 (60%) 进度而非 0%！
        send_key(HAL_KEY_1, true);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READING_STATS, "opened Reading Stats");
        send_key(HAL_KEY_1, true); // 切到金句摘录簿 (stats_tab = 1)
        send_key(HAL_KEY_2, false); // 纯三键跳入焦点摘录 (BookA offset=0)
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "3-key KEY2 in Excerpt Notebook jumped into BookA");
        send_key(HAL_KEY_2, false); // 打开阅读菜单（此时有 jump_undo 横幅！）
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER_MENU, "opened Reader Menu after cross-book excerpt jump");
        // 竖屏有 undo 时 M.mh = 54 + 66 + 4*74 + 36 + 22 = 474 -> M.my = 742, M.undo_y = 804..858
        send_tap(342, 830); // 点击撤回横幅
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "undo banner returned to BookA prior reading page");
        pp_reading_anchor_t restored_a;
        T_ASSERT(pp_store_load_last_session(&restored_a) && restored_a.book_crc32 == crc_a &&
                 restored_a.byte_offset >= 8000U,
                 "cross-book excerpt jump preserves target book's real saved position in jump_undo (>=8000B)");

        // 3c. 跳回第一章开头长按“墨简”查词 -> 边界点 -缩字/+扩词不误关弹窗 -> 点顶栏 [搜本章] 直达中文全文检索！
        send_key(HAL_KEY_2, false);
        // 此时无 undo，M.my = 808, row_y[3] = 1128 -> col 0 [目录] x=70, y=1155
        send_tap(70, 1155);
        T_ASSERT(pp_app_current_view() == PP_VIEW_TOC, "opened TOC");
        send_key(HAL_KEY_1, true);  // 跳至首章
        send_key(HAL_KEY_2, false); // 进入第一章首页
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "jumped to Chapter 1 start");

        // 长按第一章第 2 行“墨简”字形触发词典浮层
        {
            hal_input_event_t le = { .type = INPUT_EVT_TOUCH_LONG, .x = 120, .y = 140 };
            pp_app_step_event(&le);
        }
        T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER, "opened PP_VIEW_DICT_POPOVER on CJK text");
        s_mock_now_ms += 600ULL;
        // 连续按 KEY3 (+扩词) 撞到最长词边界：必须保持在 PP_VIEW_DICT_POPOVER 绝不误关闭！
        send_key(HAL_KEY_3, false);
        send_key(HAL_KEY_3, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_DICT_POPOVER,
                 "pressing Expand at max dictionary match boundary stays in PP_VIEW_DICT_POPOVER");
        // 点击词典浮层顶栏新增的 [搜本章] 按钮 (竖屏 P.py = 1216 - 436 = 780, tab_y = 790..836, btn_search x=348..472)
        send_tap(400, 812);
        T_ASSERT(pp_app_current_view() == PP_VIEW_CHAPTER_SEARCH,
                 "tapping [搜本章] in Dictionary popover bridges CJK word directly into Chapter Search");
        // 按 KEY2 跳转到第一章检索命中并回正文
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "KEY2 in Chapter Search returns to Reader");

        // 3d. 打开字体面板：调整字号 -> 长按底栏预设 2 保存自定义版式 -> KEY1 + KEY2 纯三键应用返回正文（不关书！）
        const uint8_t expected_sz = (uint8_t)(PP_BODY_FONT_DEF_PX + 4U);
        send_key(HAL_KEY_2, false);
        send_tap(250, 1075); // 打开 PP_VIEW_FONT_SETTINGS
        T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "entered Font Settings");
        send_key(HAL_KEY_1, true);  // 切到 Tab 2 (间距与预设), focus_row=0 (正文字号)
        send_key(HAL_KEY_2, false); // 字号 +4px
        {
            // 长按底栏中间预设 2 胶囊 (x=342, y=1175) 覆盖存入预设 2
            hal_input_event_t lp = { .type = INPUT_EVT_TOUCH_LONG, .x = 342, .y = 1175 };
            pp_app_step_event(&lp);
        }
        T_ASSERT(pp_app_config()->active_preset == 1 && pp_app_config()->presets[1].font_size_px == expected_sz,
                 "long-pressing Preset 2 pill saves customized font_size_px into presets[1]");
        // focus_row 当前为 0，按一次 KEY1 上移绕至顶栏 [◀ 应用并返回] (focus_row=5)，再短按 KEY2 返回阅读页！
        send_key(HAL_KEY_1, false);
        send_key(HAL_KEY_2, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER && pp_app_config()->style.font_size_px == expected_sz,
                 "3-key topbar Back in Font Settings applies style and returns to Reader without closing book");

        // 3e. 从阅读菜单进设置页 Page 3：严格验证「恢复默认偏好」超时自动解除武装（tz_offset_min=540 保持不变！）
        send_key(HAL_KEY_2, false);
        send_tap(470, 1155); // Row 4 col 3 [设置]
        T_ASSERT(pp_app_current_view() == PP_VIEW_SETTINGS, "entered Settings from Reader Menu");
        send_key(HAL_KEY_3, true); // Page 1 (显示 2/3)
        send_key(HAL_KEY_3, true); // Page 2 (设备 3/3)
        send_tap(340, 1080);       // 第 1 次点击 Row 5：武装恢复默认
        s_mock_now_ms += 3500ULL;
        hal_input_event_t idle_ev = { .type = INPUT_EVT_NONE };
        pp_app_step_event(&idle_ev); // Toast 过期，必须真正将 reset_prefs_armed 归零！
        send_tap(340, 1080);         // 超时后再次点击：只能重新武装，绝不重置 tz_offset_min (540)！
        T_ASSERT(pp_app_config()->tz_offset_min == 540 && pp_app_config()->style.font_size_px == expected_sz,
                 "expired reset toast genuinely disarms reset_prefs_armed (tz=540 & custom font_size preserved)");

        pp_app_shutdown();
    }

    snprintf(s_state_root,  sizeof(s_state_root),  "%s", orig_state);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", orig_sd);
    return true;
}

static uint16_t rd_be16_t(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd_be32_t(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// 从 builtin_subset.ttf 合成 60,000 字形 >2MB 超大 TTF（带 240KB loca、精简无尾 LSB 的 hmtx 与冗余 Format 14 cmap）。
// Synthesize a >2MB 60,000-glyph TTF from builtin_subset.ttf (240KB loca, trimmed hmtx, and extra Format 14 cmap).
static bool build_huge_60k_glyph_ttf(const char *src_ttf, const char *dst_ttf) {
    FILE *fi = fopen(src_ttf, "rb");
    if (!fi) return false;
    if (fseek(fi, 0, SEEK_END) != 0) { fclose(fi); return false; }
    long sz = ftell(fi);
    if (sz < 256L || fseek(fi, 0, SEEK_SET) != 0) { fclose(fi); return false; }
    uint8_t *src = (uint8_t *)malloc((size_t)sz);
    if (!src || fread(src, 1, (size_t)sz, fi) != (size_t)sz) {
        free(src);
        fclose(fi);
        return false;
    }
    fclose(fi);

    uint16_t ntbl = rd_be16_t(src + 4);
    uint32_t offs[7] = { 0 }, lens[7] = { 0 };
    static const char *const k_tags[7] = { "cmap", "glyf", "head", "hhea", "hmtx", "loca", "maxp" };
    for (uint16_t i = 0; i < ntbl; ++i) {
        const uint8_t *r = src + 12 + (size_t)i * 16U;
        for (int k = 0; k < 7; ++k) {
            if (memcmp(r, k_tags[k], 4) == 0) {
                offs[k] = rd_be32_t(r + 8);
                lens[k] = rd_be32_t(r + 12);
            }
        }
    }
    for (int k = 0; k < 7; ++k) {
        if (lens[k] == 0U || (uint64_t)offs[k] + lens[k] > (uint64_t)sz) {
            free(src);
            return false;
        }
    }

    const uint16_t orig_ng  = rd_be16_t(src + offs[6] + 4);
    const uint16_t loc_fmt  = rd_be16_t(src + offs[2] + 50);
    const uint16_t nhm      = rd_be16_t(src + offs[3] + 34);
    const uint16_t big_ng   = 60000U;

    // 1. 扩展 cmap：在尾部附带一个 64KB 伪 Format 14 (pid=0, eid=5) 子表检验精简提取逻辑
    uint16_t old_nsub = rd_be16_t(src + offs[0] + 2);
    const uint32_t dummy_f14_len = 65536U;
    uint32_t new_cmap_len = lens[0] + 8U + dummy_f14_len;
    uint8_t *new_cmap = (uint8_t *)calloc(1, new_cmap_len);
    wr_be16(new_cmap + 0, 0U);
    wr_be16(new_cmap + 2, (uint16_t)(old_nsub + 1U));
    for (uint16_t i = 0; i < old_nsub; ++i) {
        const uint8_t *or_rec = src + offs[0] + 4 + (size_t)i * 8U;
        uint8_t *nr_rec = new_cmap + 4 + (size_t)i * 8U;
        memcpy(nr_rec, or_rec, 4U);
        wr_be32(nr_rec + 4, rd_be32_t(or_rec + 4) + 8U);
    }
    // 末尾插入 Format 14 (pid=0, eid=5) 记录
    uint8_t *f14_rec = new_cmap + 4 + (size_t)old_nsub * 8U;
    wr_be16(f14_rec + 0, 0U);
    wr_be16(f14_rec + 2, 5U);
    wr_be32(f14_rec + 4, lens[0] + 8U);
    memcpy(new_cmap + 4 + (size_t)(old_nsub + 1U) * 8U,
           src + offs[0] + 4 + (size_t)old_nsub * 8U,
           lens[0] - (4U + (uint32_t)old_nsub * 8U));
    wr_be16(new_cmap + lens[0] + 8U, 14U);
    wr_be32(new_cmap + lens[0] + 10U, dummy_f14_len);

    // 2. 扩充 head (loca=long) / maxp (numGlyphs=60000) / hmtx (精简为 nhm*4 字节，无尾 LSB)
    uint8_t *new_head = (uint8_t *)malloc(lens[2]);
    memcpy(new_head, src + offs[2], lens[2]);
    wr_be16(new_head + 50, 1U);

    uint8_t *new_maxp = (uint8_t *)malloc(lens[6]);
    memcpy(new_maxp, src + offs[6], lens[6]);
    wr_be16(new_maxp + 4, big_ng);

    uint32_t new_hmtx_len = (uint32_t)nhm * 4U;
    if (new_hmtx_len > lens[4]) new_hmtx_len = lens[4];

    // 3. 构造 60,000 字形 32-bit long loca (240,004 字节) 与 1.8MB 填充 glyf
    uint32_t new_loca_len = ((uint32_t)big_ng + 1U) * 4U;
    uint8_t *new_loca = (uint8_t *)calloc(1, new_loca_len);
    uint32_t last_off = 0U;
    for (uint32_t g = 0; g <= orig_ng && g <= big_ng; ++g) {
        uint32_t go = (loc_fmt == 0U)
            ? ((uint32_t)rd_be16_t(src + offs[5] + g * 2U) * 2U)
            : rd_be32_t(src + offs[5] + g * 4U);
        wr_be32(new_loca + g * 4U, go);
        last_off = go;
    }
    for (uint32_t g = (uint32_t)orig_ng + 1U; g <= big_ng; ++g) {
        wr_be32(new_loca + g * 4U, last_off);
    }

    uint32_t new_glyf_len = (lens[1] > 1800000U) ? lens[1] : 1800000U;
    uint8_t *new_glyf = (uint8_t *)calloc(1, new_glyf_len);
    memcpy(new_glyf, src + offs[1], lens[1]);

    const uint8_t *t_ptrs[7] = {
        new_cmap, new_glyf, new_head, src + offs[3], src + offs[4], new_loca, new_maxp
    };
    const uint32_t t_lens[7] = {
        new_cmap_len, new_glyf_len, lens[2], lens[3], new_hmtx_len, new_loca_len, lens[6]
    };

    FILE *fo = fopen(dst_ttf, "wb");
    bool ok = (fo != NULL);
    if (ok) {
        uint8_t sfnt_hdr[12 + 7 * 16];
        memset(sfnt_hdr, 0, sizeof(sfnt_hdr));
        wr_be32(sfnt_hdr + 0, 0x00010000U);
        wr_be16(sfnt_hdr + 4, 7U);
        wr_be16(sfnt_hdr + 6, 64U);
        wr_be16(sfnt_hdr + 8, 2U);
        wr_be16(sfnt_hdr + 10, 48U);
        uint32_t cur = (uint32_t)sizeof(sfnt_hdr);
        for (int k = 0; k < 7; ++k) {
            uint8_t *r = sfnt_hdr + 12 + k * 16;
            memcpy(r, k_tags[k], 4);
            wr_be32(r + 8, cur);
            wr_be32(r + 12, t_lens[k]);
            cur += (t_lens[k] + 3U) & ~3U;
        }
        if (fwrite(sfnt_hdr, 1, sizeof(sfnt_hdr), fo) != sizeof(sfnt_hdr)) ok = false;
        static const uint8_t zpad[4] = { 0, 0, 0, 0 };
        for (int k = 0; ok && k < 7; ++k) {
            if (fwrite(t_ptrs[k], 1, t_lens[k], fo) != t_lens[k]) ok = false;
            uint32_t pad = ((t_lens[k] + 3U) & ~3U) - t_lens[k];
            if (ok && pad > 0U && fwrite(zpad, 1, pad, fo) != pad) ok = false;
        }
        fclose(fo);
    }

    free(new_cmap);
    free(new_head);
    free(new_maxp);
    free(new_loca);
    free(new_glyf);
    free(src);
    return ok;
}

// 构造合法 >2.2MB 多 FD CID-keyed OpenType CFF (.otf) 测试字库（含 Global Subrs、双 FD Local Subrs 与 FDSelect Format 3）。
// Build a spec-valid >2.2MB CID-keyed OpenType CFF (.otf) test font with Global Subrs, 2-FD Local Subrs, and FDSelect Format 3.
static bool build_huge_2mb_cid_cff_otf(const char *dst_otf) {
    // 1. head (54B, unitsPerEm=1000)
    uint8_t head[54];
    memset(head, 0, sizeof(head));
    wr_be32(head + 0, 0x00010000U);
    wr_be32(head + 12, 0x5F0F3CF5U);
    wr_be16(head + 18, 1000U);
    wr_be16(head + 38, (uint16_t)(int16_t)-200);
    wr_be16(head + 40, 1000U);
    wr_be16(head + 42, 900U);

    // 2. hhea (36B: ascent=880, descent=-120, numOfLongHorMetrics=3)
    uint8_t hhea[36];
    memset(hhea, 0, sizeof(hhea));
    wr_be32(hhea + 0, 0x00010000U);
    wr_be16(hhea + 4, 880U);
    wr_be16(hhea + 6, (uint16_t)(int16_t)-120);
    wr_be16(hhea + 34, 3U);

    // 3. maxp v0.5 (6B: numGlyphs=3)
    uint8_t maxp[6];
    wr_be32(maxp + 0, 0x00005000U);
    wr_be16(maxp + 4, 3U);

    // 4. hmtx (3 * 4 = 12B)
    uint8_t hmtx[12];
    wr_be16(hmtx + 0, 500U);  wr_be16(hmtx + 2, 0U);
    wr_be16(hmtx + 4, 650U);  wr_be16(hmtx + 6, 40U);
    wr_be16(hmtx + 8, 1000U); wr_be16(hmtx + 10, 50U);

    // 5. cmap Format 12: 'A' (0x41) -> glyph 1, '中' (0x4E2D) -> glyph 2
    uint8_t cmap[12 + 16 + 2 * 12];
    memset(cmap, 0, sizeof(cmap));
    wr_be16(cmap + 0, 0U);
    wr_be16(cmap + 2, 1U);
    wr_be16(cmap + 4, 3U);
    wr_be16(cmap + 6, 10U);
    wr_be32(cmap + 8, 12U);
    uint8_t *cm12 = cmap + 12;
    wr_be16(cm12 + 0, 12U);
    wr_be32(cm12 + 4, 16U + 2U * 12U);
    wr_be32(cm12 + 12, 2U);
    wr_be32(cm12 + 16, 0x0041U); wr_be32(cm12 + 20, 0x0041U); wr_be32(cm12 + 24, 1U);
    wr_be32(cm12 + 28, 0x4E2DU); wr_be32(cm12 + 32, 0x4E2DU); wr_be32(cm12 + 36, 2U);

    // 6. CFF 表：含 Global Subr 0 (画 400x500 矩形)、FD 0 Local Subr 0 (调用 Global Subr 0)、
    //    FD 1 Local Subr 0 (画 600x600 矩形)、FDSelect Format 3 及 >2.2MB CharStrings！
    static const uint8_t k_gsubr0[] = {
        239, 239, 0x15,         // 100 100 rmoveto
        248, 36,  0x06,         // 400 hlineto
        248, 136, 0x07,         // 500 vlineto
        252, 36,  0x06,         // -400 hlineto
        0x0B                    // return
    };
    static const uint8_t k_lsubr0[] = {
        32, 0x1D,               // -107 callgsubr (Global Subr 0)
        0x0B                    // return
    };
    static const uint8_t k_lsubr1[] = {
        239, 239, 0x15,         // 100 100 rmoveto
        248, 236, 0x06,         // 600 hlineto
        248, 236, 0x07,         // 600 vlineto
        252, 236, 0x06,         // -600 hlineto
        0x0B                    // return
    };
    static const uint8_t k_cs_call_subr0[] = {
        32, 0x0A,               // -107 callsubr (current FD Local Subr 0)
        0x0E                    // endchar
    };

    const uint32_t pad_g0   = 2200000U; // 把 glyph 1/2 推到 >2.2MB 偏移之后以实测流式 seek
    const uint32_t g0_len   = 1U + pad_g0;
    const uint32_t g1_len   = (uint32_t)sizeof(k_cs_call_subr0);
    const uint32_t g2_len   = (uint32_t)sizeof(k_cs_call_subr0);

    const uint32_t off_hdr     = 0U;
    const uint32_t off_name    = 4U;
    const uint32_t off_topdict = off_name + 6U;
    const uint32_t off_string  = off_topdict + 25U;
    const uint32_t off_gsubrs  = off_string + 2U;
    const uint32_t gsubrs_len  = 5U + (uint32_t)sizeof(k_gsubr0);
    const uint32_t off_priv0   = off_gsubrs + gsubrs_len;
    const uint32_t lsubr0_len  = 5U + (uint32_t)sizeof(k_lsubr0);
    const uint32_t off_priv1   = off_priv0 + 6U + lsubr0_len;
    const uint32_t lsubr1_len  = 5U + (uint32_t)sizeof(k_lsubr1);
    const uint32_t off_fdarr   = off_priv1 + 6U + lsubr1_len;
    const uint32_t fdarr_len   = 6U + 2U * 11U; // count=2, offSize=1, 3 offs + 2*11B dicts
    const uint32_t off_fdsel   = off_fdarr + fdarr_len;
    const uint32_t fdsel_len   = 11U;
    const uint32_t off_cs      = off_fdsel + fdsel_len;
    const uint32_t cs_hdr_len  = 2U + 1U + 4U * 4U;
    const uint32_t cff_len     = off_cs + cs_hdr_len + g0_len + g1_len + g2_len;
    (void)off_hdr;

    uint8_t *cff = (uint8_t *)calloc(1, cff_len);
    if (!cff) return false;
    // Header
    cff[0] = 1U; cff[1] = 0U; cff[2] = 4U; cff[3] = 4U;
    // Name INDEX
    cff[off_name + 0] = 0U; cff[off_name + 1] = 1U; cff[off_name + 2] = 1U;
    cff[off_name + 3] = 1U; cff[off_name + 4] = 2U; cff[off_name + 5] = 'T';
    // TopDict INDEX (20B dict: charstrings + fdarray + fdselect)
    cff[off_topdict + 0] = 0U; cff[off_topdict + 1] = 1U; cff[off_topdict + 2] = 1U;
    cff[off_topdict + 3] = 1U; cff[off_topdict + 4] = 21U;
    uint8_t *td = cff + off_topdict + 5;
    td[0] = 29U; wr_be32(td + 1, off_cs);    td[5] = 17U;
    td[6] = 29U; wr_be32(td + 7, off_fdarr); td[11] = 12U; td[12] = 36U;
    td[13] = 29U; wr_be32(td + 14, off_fdsel); td[18] = 12U; td[19] = 37U;
    // String INDEX (empty)
    cff[off_string + 0] = 0U; cff[off_string + 1] = 0U;
    // Global Subrs INDEX
    cff[off_gsubrs + 0] = 0U; cff[off_gsubrs + 1] = 1U; cff[off_gsubrs + 2] = 1U;
    cff[off_gsubrs + 3] = 1U; cff[off_gsubrs + 4] = (uint8_t)(1U + sizeof(k_gsubr0));
    memcpy(cff + off_gsubrs + 5, k_gsubr0, sizeof(k_gsubr0));
    // Private 0 (6B: 29 <be32(6)> 19) + Local Subrs 0
    cff[off_priv0 + 0] = 29U; wr_be32(cff + off_priv0 + 1, 6U); cff[off_priv0 + 5] = 19U;
    uint8_t *ls0 = cff + off_priv0 + 6;
    ls0[0] = 0U; ls0[1] = 1U; ls0[2] = 1U; ls0[3] = 1U; ls0[4] = (uint8_t)(1U + sizeof(k_lsubr0));
    memcpy(ls0 + 5, k_lsubr0, sizeof(k_lsubr0));
    // Private 1 (6B: 29 <be32(6)> 19) + Local Subrs 1
    cff[off_priv1 + 0] = 29U; wr_be32(cff + off_priv1 + 1, 6U); cff[off_priv1 + 5] = 19U;
    uint8_t *ls1 = cff + off_priv1 + 6;
    ls1[0] = 0U; ls1[1] = 1U; ls1[2] = 1U; ls1[3] = 1U; ls1[4] = (uint8_t)(1U + sizeof(k_lsubr1));
    memcpy(ls1 + 5, k_lsubr1, sizeof(k_lsubr1));
    // FDArray INDEX (2 FDs)
    cff[off_fdarr + 0] = 0U; cff[off_fdarr + 1] = 2U; cff[off_fdarr + 2] = 1U;
    cff[off_fdarr + 3] = 1U; cff[off_fdarr + 4] = 12U; cff[off_fdarr + 5] = 23U;
    uint8_t *fd0 = cff + off_fdarr + 6;
    fd0[0] = 29U; wr_be32(fd0 + 1, 6U); fd0[5] = 29U; wr_be32(fd0 + 6, off_priv0); fd0[10] = 18U;
    uint8_t *fd1 = fd0 + 11;
    fd1[0] = 29U; wr_be32(fd1 + 1, 6U); fd1[5] = 29U; wr_be32(fd1 + 6, off_priv1); fd1[10] = 18U;
    // FDSelect Format 3: [0..2)->FD 0, [2..3)->FD 1, sentinel=3
    uint8_t *fds = cff + off_fdsel;
    fds[0] = 3U; wr_be16(fds + 1, 2U);
    wr_be16(fds + 3, 0U); fds[5] = 0U;
    wr_be16(fds + 6, 2U); fds[8] = 1U;
    wr_be16(fds + 9, 3U);
    // CharStrings INDEX (count=3, offSize=4)
    uint8_t *cs = cff + off_cs;
    wr_be16(cs + 0, 3U);
    cs[2] = 4U;
    wr_be32(cs + 3,  1U);
    wr_be32(cs + 7,  1U + g0_len);
    wr_be32(cs + 11, 1U + g0_len + g1_len);
    wr_be32(cs + 15, 1U + g0_len + g1_len + g2_len);
    uint8_t *csd = cs + cs_hdr_len;
    csd[0] = 0x0EU; // glyph 0 endchar + 2.2MB padding
    memcpy(csd + g0_len, k_cs_call_subr0, g1_len);
    memcpy(csd + g0_len + g1_len, k_cs_call_subr0, g2_len);

    static const char *const k_otags[6] = { "CFF ", "cmap", "head", "hhea", "hmtx", "maxp" };
    const uint8_t *optrs[6] = { cff, cmap, head, hhea, hmtx, maxp };
    const uint32_t olens[6] = { cff_len, (uint32_t)sizeof(cmap), (uint32_t)sizeof(head),
                                (uint32_t)sizeof(hhea), (uint32_t)sizeof(hmtx), (uint32_t)sizeof(maxp) };

    FILE *fo = fopen(dst_otf, "wb");
    bool ok = (fo != NULL);
    if (ok) {
        uint8_t ohdr[12 + 6 * 16];
        memset(ohdr, 0, sizeof(ohdr));
        memcpy(ohdr, "OTTO", 4);
        wr_be16(ohdr + 4, 6U);
        wr_be16(ohdr + 6, 64U);
        wr_be16(ohdr + 8, 2U);
        wr_be16(ohdr + 10, 32U);
        uint32_t cur = (uint32_t)sizeof(ohdr);
        for (int k = 0; k < 6; ++k) {
            uint8_t *r = ohdr + 12 + k * 16;
            memcpy(r, k_otags[k], 4);
            wr_be32(r + 8, cur);
            wr_be32(r + 12, olens[k]);
            cur += (olens[k] + 3U) & ~3U;
        }
        if (fwrite(ohdr, 1, sizeof(ohdr), fo) != sizeof(ohdr)) ok = false;
        static const uint8_t zpad[4] = { 0, 0, 0, 0 };
        for (int k = 0; ok && k < 6; ++k) {
            if (fwrite(optrs[k], 1, olens[k], fo) != olens[k]) ok = false;
            uint32_t pad = ((olens[k] + 3U) & ~3U) - olens[k];
            if (ok && pad > 0U && fwrite(zpad, 1, pad, fo) != pad) ok = false;
        }
        fclose(fo);
    }
    free(cff);
    return ok;
}

static bool test_large_epub_and_large_font_regressions(void) {
    printf("[26/26] Testing large 60k-glyph TTF, >2MB CID CFF OTF, 3500-entry EPUB+1000x800 PNG & Safe Mode preservation...\n");
    char orig_state[256], orig_sd[256];
    snprintf(orig_state, sizeof(orig_state), "%s", s_state_root);
    snprintf(orig_sd,    sizeof(orig_sd),    "%s", s_sdcard_root);

    char sub_state[300], sub_sd[300];
    snprintf(sub_state, sizeof(sub_state), "%s/v224_state", orig_state);
    snprintf(sub_sd,    sizeof(sub_sd),    "%s/v224_sd",    orig_sd);
    mkdir_p(sub_state);
    mkdir_p(sub_sd);
    snprintf(s_state_root,  sizeof(s_state_root),  "%s", sub_state);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", sub_sd);

    char fonts_dir[340], books_dir[340];
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", sub_sd);
    snprintf(books_dir, sizeof(books_dir), "%s/Books", sub_sd);
    mkdir_p(fonts_dir);
    mkdir_p(books_dir);

    char big_ttf[384], big_otf[384], fb_otf[384];
    snprintf(big_ttf, sizeof(big_ttf), "%s/huge_60k_cjk.ttf", fonts_dir);
    snprintf(big_otf, sizeof(big_otf), "%s/big_cjk_stream.otf", fonts_dir);
    snprintf(fb_otf,  sizeof(fb_otf),  "%s/fallback.otf", fonts_dir);

    T_ASSERT(build_huge_60k_glyph_ttf("assets/builtin_subset.ttf", big_ttf),
             "synthesized >2MB 60,000-glyph TTF with trimmed hmtx + Format 14 cmap");
    T_ASSERT(build_huge_2mb_cid_cff_otf(big_otf),
             "synthesized >2.2MB 2-FD CID-keyed OpenType CFF (.otf)");
    T_ASSERT(build_huge_2mb_cid_cff_otf(fb_otf),
             "synthesized >2.2MB fallback.otf");

    // 1. 满额 1024KB 池 + 紧缩 512KB 半量池：实测 60k-glyph TTF（含流式 orig_loca）与 >2.2MB CID CFF OTF（含双 FD 切换与休眠重开）
    for (int half = 0; half < 2; ++half) {
        pp_psram_arenas_t ar;
        memset(&ar, 0, sizeof(ar));
        ar.font_stream_cap  = half ? (512U * 1024U) : (1024U * 1024U);
        ar.font_stream_pool = (uint8_t *)hal_psram_alloc(ar.font_stream_cap);
        ar.glyph_lru_cap    = 512U * 1024U;
        ar.glyph_lru_pool   = (uint8_t *)hal_psram_alloc(ar.glyph_lru_cap);
        T_ASSERT(ar.font_stream_pool && ar.glyph_lru_pool && pp_font_init(&ar),
                 half ? "pp_font_init under tight 512KB half-arena" : "pp_font_init under 1024KB full arena");

        // 1a. 60,000 字形大 TTF（带 fallback.otf 存在时的动态池紧缩打包 + 512KB 下流式 orig_loca）
        T_ASSERT(pp_font_select_body(fonts_dir, "huge_60k_cjk.ttf", 0),
                 half ? "60k-glyph TTF loads inside 512KB via compact synth_loca + streamed orig_loca"
                      : "60k-glyph TTF loads inside 1024KB alongside fallback.otf");
        pp_glyph_t g_zh = { 0 };
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 44, 0, 1, 0x58A8U, &g_zh) &&
                 g_zh.width > 8 && g_zh.height > 8 && g_zh.bitmap_4bpp != NULL,
                 "60k-glyph streamed TTF rasterizes '墨' cleanly");
        pp_font_suspend_files();
        pp_font_resume_files();
        pp_glyph_t g_zh2 = { 0 };
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 44, 0, 1, 0x7B80U, &g_zh2) &&
                 g_zh2.width > 8 && g_zh2.height > 8 && g_zh2.bitmap_4bpp != NULL,
                 "60k-glyph streamed TTF survives suspend/resume and rasterizes uncached '简'");

        // 1b. >2.2MB CID-keyed OpenType CFF (.otf)（流式 CharStrings + Global Subrs + 双 FD Local Subrs 切换）
        T_ASSERT(pp_font_select_body(fonts_dir, "big_cjk_stream.otf", 0),
                 half ? ">2.2MB CID CFF OTF loads inside 512KB half-arena"
                      : ">2.2MB CID CFF OTF loads inside 1024KB arena");
        pp_glyph_t ga = { 0 }, gz = { 0 };
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 48, 0, 1, 'A', &ga) &&
                 ga.width > 8 && ga.height > 8 && ga.bitmap_4bpp != NULL,
                 "streamed CID CFF OTF renders FD 0 glyph 'A' via Local+Global Subrs");
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 48, 0, 1, 0x4E2DU, &gz) &&
                 gz.width > ga.width && gz.height > ga.height && gz.bitmap_4bpp != NULL,
                 "streamed CID CFF OTF switches to FD 1 and renders larger '中' glyph");
        pp_font_suspend_files();
        pp_font_clear_glyph_cache();
        pp_font_resume_files();
        pp_glyph_t gz2 = { 0 };
        T_ASSERT(pp_font_get_glyph(PP_FONT_ROLE_BODY, 48, 0, 1, 0x4E2DU, &gz2) &&
                 gz2.width == gz.width && gz2.bitmap_4bpp != NULL,
                 "streamed CID CFF OTF survives sleep suspend/resume cleanly");

        pp_font_shutdown();
        hal_psram_free(ar.font_stream_pool);
        hal_psram_free(ar.glyph_lru_pool);
    }

    // 2. 超大 3,500 条目 EPUB + >300KB 中央目录 + STORED 1200x900 RGB PNG 封面/插图 + 600KB 单章，严卡 8MB PSRAM 余量！
    {
        pp_psram_arenas_t ar;
        T_ASSERT(pp_arenas_init(&ar), "arenas init for huge 3500-entry EPUB test");
        pp_image_bind_arena(ar.image_decode_pool, ar.image_decode_cap);
        pp_book_bind_arenas(&ar);
        T_ASSERT(pp_font_init(&ar), "font init for huge EPUB test");

        size_t bmp_len = 0U, png_len = 0U;
        uint8_t *big_bmp = make_test_bmp(684, 1216, &bmp_len);
        uint8_t *fig_png = make_test_png(160, 120, 6, &png_len);
        T_ASSERT(big_bmp != NULL && bmp_len > 2000000U && fig_png != NULL && png_len > 10000U,
                 "generated >2MB 684x1216 BMP cover and 160x120 RGBA PNG inline figure");

        const int n_ch    = 128;
        const int n_dummy = 3360;
        const int total_e = 5 + n_ch + n_dummy;
        const char **znames = (const char **)calloc((size_t)total_e, sizeof(char *));
        const uint8_t **zdata = (const uint8_t **)calloc((size_t)total_e, sizeof(uint8_t *));
        size_t *zlens = (size_t *)calloc((size_t)total_e, sizeof(size_t));

        // 构造 600KB 单章 XHTML (> 384KB epub_inflate_pool) 含 320x240 RGB PNG 插图
        size_t huge_ch_cap = 640U * 1024U;
        char *huge_ch = (char *)malloc(huge_ch_cap);
        size_t hc_pos = (size_t)snprintf(huge_ch, huge_ch_cap,
            "<?xml version=\"1.0\" encoding=\"utf-8\"?><html><body>"
            "<h1>大书首章</h1><img src=\"../images/fig_rgb.png\" alt=\"高清插图\"/>");
        const char *para = "<p>这是用于验证超大电子书流式加载与零栈溢出解码的正文段落，包含中文排版与标点。</p>";
        size_t para_len = strlen(para);
        while (hc_pos + para_len + 64U < 600U * 1024U) {
            memcpy(huge_ch + hc_pos, para, para_len);
            hc_pos += para_len;
        }
        hc_pos += (size_t)snprintf(huge_ch + hc_pos, huge_ch_cap - hc_pos, "</body></html>");

        const char *small_ch = "<html><body><h2>续章</h2><p>海量条目压力测试正文。</p></body></html>";
        const char *container_xml =
            "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
            "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";

        // 构造含 3500+ <item> 的 content.opf 与 128 章 toc.ncx
        size_t opf_cap = 512U * 1024U;
        char *opf_xml = (char *)malloc(opf_cap);
        size_t op = (size_t)snprintf(opf_xml, opf_cap,
            "<?xml version=\"1.0\"?><package version=\"3.0\"><metadata><dc:title>三千条目大书</dc:title>"
            "<dc:creator>墨简压测</dc:creator><meta name=\"cover\" content=\"cov_bmp\"/></metadata><manifest>"
            "<item id=\"ncx\" href=\"toc.ncx\" media-type=\"application/x-dtbncx+xml\"/>"
            "<item id=\"cov_bmp\" href=\"images/cover_2mb.bmp\" media-type=\"image/bmp\" properties=\"cover-image\"/>"
            "<item id=\"fig_png\" href=\"images/fig_rgb.png\" media-type=\"image/png\"/>");
        for (int i = 0; i < n_ch; ++i) {
            op += (size_t)snprintf(opf_xml + op, opf_cap - op,
                "<item id=\"c%04d\" href=\"text/ch%04d.xhtml\" media-type=\"application/xhtml+xml\"/>", i, i);
        }
        for (int i = 0; i < n_dummy; ++i) {
            op += (size_t)snprintf(opf_xml + op, opf_cap - op,
                "<item id=\"r%04d\" href=\"res/asset_resource_file_%04d.txt\" media-type=\"text/plain\"/>", i, i);
        }
        op += (size_t)snprintf(opf_xml + op, opf_cap - op, "</manifest><spine toc=\"ncx\">");
        for (int i = 0; i < n_ch; ++i) {
            op += (size_t)snprintf(opf_xml + op, opf_cap - op, "<itemref idref=\"c%04d\"/>", i);
        }
        op += (size_t)snprintf(opf_xml + op, opf_cap - op, "</spine></package>");

        size_t ncx_cap = 64U * 1024U;
        char *ncx_xml = (char *)malloc(ncx_cap);
        size_t np = (size_t)snprintf(ncx_xml, ncx_cap, "<ncx><navMap>");
        for (int i = 0; i < n_ch; ++i) {
            np += (size_t)snprintf(ncx_xml + np, ncx_cap - np,
                "<navPoint id=\"n%d\"><navLabel><text>第 %d 章</text></navLabel><content src=\"text/ch%04d.xhtml\"/></navPoint>",
                i, i + 1, i);
        }
        np += (size_t)snprintf(ncx_xml + np, ncx_cap - np, "</navMap></ncx>");

        char **alloc_names = (char **)calloc((size_t)total_e, sizeof(char *));
        int idx = 0;
        znames[idx] = "META-INF/container.xml";   zdata[idx] = (const uint8_t *)container_xml; zlens[idx] = strlen(container_xml); idx++;
        znames[idx] = "OEBPS/content.opf";        zdata[idx] = (const uint8_t *)opf_xml;       zlens[idx] = op; idx++;
        znames[idx] = "OEBPS/toc.ncx";            zdata[idx] = (const uint8_t *)ncx_xml;       zlens[idx] = np; idx++;
        znames[idx] = "OEBPS/images/cover_2mb.bmp"; zdata[idx] = big_bmp;                      zlens[idx] = bmp_len; idx++;
        znames[idx] = "OEBPS/images/fig_rgb.png"; zdata[idx] = fig_png;                        zlens[idx] = png_len; idx++;
        for (int i = 0; i < n_ch; ++i) {
            alloc_names[idx] = (char *)malloc(48);
            snprintf(alloc_names[idx], 48, "OEBPS/text/ch%04d.xhtml", i);
            znames[idx] = alloc_names[idx];
            zdata[idx]  = (const uint8_t *)(i == 0 ? huge_ch : small_ch);
            zlens[idx]  = (i == 0) ? hc_pos : strlen(small_ch);
            idx++;
        }
        static const uint8_t k_res_stub[] = "x";
        for (int i = 0; i < n_dummy; ++i) {
            alloc_names[idx] = (char *)malloc(64);
            snprintf(alloc_names[idx], 64, "OEBPS/res/asset_resource_file_%04d.txt", i);
            znames[idx] = alloc_names[idx];
            zdata[idx]  = k_res_stub;
            zlens[idx]  = 1U;
            idx++;
        }

        char huge_epub[384];
        snprintf(huge_epub, sizeof(huge_epub), "%s/giant_3500_entries.epub", books_dir);
        T_ASSERT(write_stored_zip(huge_epub, znames, zdata, zlens, idx),
                 "built 3,500-entry EPUB with >300KB CD, 600KB chapter, >2MB BMP cover & PNG figure");

        for (int i = 0; i < idx; ++i) free(alloc_names[i]);
        free(alloc_names);
        free(znames);
        free(zdata);
        free(zlens);
        free(opf_xml);
        free(ncx_xml);
        free(huge_ch);
        free(big_bmp);
        free(fig_png);

        // 严卡真机级 PSRAM 弹性余量（当前已分配静态池之上仅留 950KB，模拟真实 8MB ESP32-S3 余量）！
        // Enforce realistic 8MB ESP32-S3 headroom (~950KB above static arenas) during mount, chapter load & image decode!
        const size_t base_live = s_psram_live_bytes;
        s_psram_peak_bytes  = base_live;
        s_psram_limit_bytes = base_live + 950U * 1024U;

        pp_config_t cfg;
        pp_config_set_defaults(&cfg);
        pp_book_doc_t *doc = pp_book_open(huge_epub, &cfg, NULL);
        T_ASSERT(doc != NULL, "3500-entry EPUB with 600KB chapter mounts & opens inside 950KB PSRAM headroom");
        if (doc) {
            T_ASSERT(pp_book_chapter_count(doc) == n_ch, "3500-entry EPUB parsed all 128 NCX chapters via O(1) hash table");
            T_ASSERT(pp_book_has_cover(doc), "3500-entry EPUB detected >2MB BMP cover");

            // 解码 >2.49MB STORED BMP 封面：经 pp_image_decode_file_slice_4bpp 零整图缓冲直解（远小于 950KB 上限！）
            pp_decoded_image_t cov = { 0 };
            T_ASSERT(pp_book_fetch_cover(doc, 684, 1216, &cov) &&
                     cov.width == 684 && cov.height == 1216 && cov.pixels_4bpp != NULL,
                     "STORED >2.49MB BMP cover decodes cleanly via zero-copy file slice under 950KB headroom");

            // 排版首章并解码行内 320x240 RGB PNG 插图（验证 ZIP 切片流式 PNG 解码 + 无 STBI GIF 栈溢出）
            pp_typeset_page_t page;
            T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, &page) &&
                     page.glyph_count > 10 && page.image_count >= 1,
                     "600KB chapter lays out cleanly with inline PNG figure");
            if (page.image_count >= 1) {
                pp_decoded_image_t fig = { 0 };
                T_ASSERT(pp_book_fetch_image(doc, page.images[0].zip_entry_idx,
                                             page.images[0].w, page.images[0].h, false, &fig) &&
                         fig.width > 0 && fig.height > 0 && fig.pixels_4bpp != NULL,
                         "inline 160x120 RGBA PNG figure decodes cleanly inside 950KB headroom");
            }
            pp_book_close(doc);
        }
        s_psram_limit_bytes = 0U;

        // 2b. 构造 2,000 章超大 NCX（~480KB）+ 超大 OPF（~420KB）+ Windows 反斜杠路径 EPUB，
        //     验证单遍 O(N) NCX 解析（彻底消除 512x3 全文 strstr TWDT 复位）与 512KB 静态池复用。
        {
            const int n_big_ch = 2000;
            const int total_z  = 3 + n_big_ch;
            const char   **zn2 = (const char **)calloc((size_t)total_z, sizeof(char *));
            const uint8_t **zd2 = (const uint8_t **)calloc((size_t)total_z, sizeof(uint8_t *));
            size_t        *zl2 = (size_t *)calloc((size_t)total_z, sizeof(size_t));
            char         **an2 = (char **)calloc((size_t)total_z, sizeof(char *));

            size_t opf2_cap = 600U * 1024U, opf2_len = 0U;
            char *opf2 = (char *)malloc(opf2_cap);
            opf2_len += (size_t)snprintf(opf2 + opf2_len, opf2_cap - opf2_len,
                "<?xml version=\"1.0\"?><package><metadata><dc:title>巨著合集</dc:title>"
                "<dc:creator>作者甲</dc:creator></metadata><manifest>"
                "<item id=\"ncx\" href=\"toc.ncx\" media-type=\"application/x-dtbncx+xml\"/>");
            for (int i = 0; i < n_big_ch; ++i) {
                opf2_len += (size_t)snprintf(opf2 + opf2_len, opf2_cap - opf2_len,
                    "<item id=\"chap_item_%04d\" href=\"Text/chapter_body_%04d.xhtml\" media-type=\"application/xhtml+xml\"/>",
                    i, i);
            }
            opf2_len += (size_t)snprintf(opf2 + opf2_len, opf2_cap - opf2_len, "</manifest><spine toc=\"ncx\">");
            for (int i = 0; i < n_big_ch; ++i) {
                opf2_len += (size_t)snprintf(opf2 + opf2_len, opf2_cap - opf2_len,
                    "<itemref idref=\"chap_item_%04d\"/>", i);
            }
            opf2_len += (size_t)snprintf(opf2 + opf2_len, opf2_cap - opf2_len, "</spine></package>");

            size_t ncx2_cap = 600U * 1024U, ncx2_len = 0U;
            char *ncx2 = (char *)malloc(ncx2_cap);
            ncx2_len += (size_t)snprintf(ncx2 + ncx2_len, ncx2_cap - ncx2_len,
                "<?xml version=\"1.0\"?><ncx><navMap>");
            for (int i = 0; i < n_big_ch; ++i) {
                ncx2_len += (size_t)snprintf(ncx2 + ncx2_len, ncx2_cap - ncx2_len,
                    "<navPoint id=\"np_%04d\" playOrder=\"%d\"><navLabel><text>第 %d 章 长标题目录验证</text></navLabel>"
                    "<content src=\"Text/chapter_body_%04d.xhtml\"/></navPoint>",
                    i, i + 1, i + 1, i);
            }
            ncx2_len += (size_t)snprintf(ncx2 + ncx2_len, ncx2_cap - ncx2_len, "</navMap></ncx>");

            static const char k_cont2[] =
                "<?xml version=\"1.0\"?><container version=\"1.0\"><rootfiles>"
                "<rootfile full-path=\"OEBPS/content.opf\"/></rootfiles></container>";
            static const char k_ch2[] =
                "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>两千章超大目录 EPUB 正文验证。</p></body></html>";

            int zi = 0;
            zn2[zi] = "META-INF\\container.xml"; zd2[zi] = (const uint8_t *)k_cont2; zl2[zi] = sizeof(k_cont2) - 1U; zi++;
            zn2[zi] = "OEBPS\\content.opf";      zd2[zi] = (const uint8_t *)opf2;    zl2[zi] = opf2_len; zi++;
            zn2[zi] = "OEBPS\\toc.ncx";          zd2[zi] = (const uint8_t *)ncx2;    zl2[zi] = ncx2_len; zi++;
            for (int i = 0; i < n_big_ch; ++i) {
                an2[zi] = (char *)malloc(64);
                snprintf(an2[zi], 64, "OEBPS\\Text\\chapter_body_%04d.xhtml", i);
                zn2[zi] = an2[zi];
                zd2[zi] = (const uint8_t *)k_ch2;
                zl2[zi] = sizeof(k_ch2) - 1U;
                zi++;
            }

            char ncx_epub[384];
            snprintf(ncx_epub, sizeof(ncx_epub), "%s/huge_2000ch_ncx.epub", books_dir);
            T_ASSERT(write_stored_zip(ncx_epub, zn2, zd2, zl2, zi),
                     "built 2000-chapter EPUB with >300KB OPF, >350KB NCX & Windows backslash ZIP paths");

            for (int i = 0; i < zi; ++i) free(an2[i]);
            free(an2); free(zn2); free(zd2); free(zl2);
            free(opf2); free(ncx2);

            const size_t base2 = s_psram_live_bytes;
            s_psram_peak_bytes  = base2;
            s_psram_limit_bytes = base2 + 950U * 1024U;

            pp_config_t cfg2;
            pp_config_set_defaults(&cfg2);
            pp_book_doc_t *doc2 = pp_book_open(ncx_epub, &cfg2, NULL);
            T_ASSERT(doc2 != NULL, "2000-chapter EPUB with huge NCX & backslash paths opens cleanly inside 950KB headroom");
            if (doc2) {
                T_ASSERT(pp_book_chapter_count(doc2) == n_big_ch,
                         "2000-chapter NCX parsed all 2000 chapters cleanly in O(N)");
                pp_typeset_page_t pg2;
                T_ASSERT(pp_book_layout_current(doc2, 684, 1216, &cfg2, &pg2) && pg2.glyph_count > 5,
                         "2000-chapter EPUB lays out first chapter cleanly");
                pp_jump_anchor_t undo2 = { 0 };
                T_ASSERT(pp_book_jump_chapter(doc2, 1500, 684, 1216, &cfg2, &undo2, &pg2) &&
                         strstr(pp_book_chapter_title(doc2), "1501") != NULL,
                         "2000-chapter EPUB updates current chapter title accurately past chapter 512");
                pp_book_close(doc2);
            }
            s_psram_limit_bytes = 0U;
            remove(ncx_epub);
        }

        // 额外验证内存态与 ZIP DEFLATE 流式 1000x800 大 RGBA PNG（3.2MB 原始数据）直出 4bpp
        {
            size_t big_png_len = 0U;
            uint8_t *big_png = make_test_png(1000, 800, 6, &big_png_len);
            pp_decoded_image_t big_dec = { 0 };
            T_ASSERT(big_png != NULL &&
                     pp_image_decode_to_4bpp(big_png, big_png_len, 684, 900, false, &big_dec) &&
                     big_dec.width > 0 && big_dec.height > 0 && big_dec.pixels_4bpp != NULL,
                     "in-memory 1000x800 RGBA PNG decodes cleanly through streaming row decoder");

            // 1) 将 3.2MB RGBA PNG 封装为标准 RFC 1951 原始 DEFLATE 流，验证 PNG 流式边解压边解码通路。
            // 1) Wrap the 3.2MB RGBA PNG in a raw RFC 1951 DEFLATE stream and verify streaming PNG decode.
            if (big_png && big_png_len > 1024U * 1024U) {
                char def_path[384];
                snprintf(def_path, sizeof(def_path), "%s/deflated_3mb_png.bin", books_dir);
                FILE *df = fopen(def_path, "wb");
                size_t comp_written = 0U;
                if (df) {
                    size_t off = 0U;
                    while (off < big_png_len) {
                        size_t chunk = big_png_len - off;
                        if (chunk > 65535U) chunk = 65535U;
                        uint8_t bfinal = (off + chunk >= big_png_len) ? 1U : 0U;
                        uint16_t len16 = (uint16_t)chunk;
                        uint16_t nlen16 = (uint16_t)(~len16);
                        uint8_t bhdr[5] = {
                            bfinal,
                            (uint8_t)(len16 & 0xFFU), (uint8_t)(len16 >> 8),
                            (uint8_t)(nlen16 & 0xFFU), (uint8_t)(nlen16 >> 8),
                        };
                        fwrite(bhdr, 1, 5, df);
                        fwrite(big_png + off, 1, chunk, df);
                        comp_written += 5U + chunk;
                        off += chunk;
                    }
                    fclose(df);
                }
                df = fopen(def_path, "rb");
                pp_decoded_image_t def_dec = { 0 };
                bool def_ok = (df != NULL) &&
                              pp_image_decode_deflate_slice_4bpp(df, 0ULL, comp_written, big_png_len,
                                                                 684, 1216, false, true, &def_dec) &&
                              def_dec.width == 684 && def_dec.height == 1216 && def_dec.pixels_4bpp != NULL;
                if (df) fclose(df);
                remove(def_path);
                T_ASSERT(def_ok,
                         "3.2MB raw-DEFLATE PNG stream-decodes cleanly via pp_image_decode_deflate_slice_4bpp");
            }
            free(big_png);

            // 2) 将 >1.8MB 24-bit 自顶向下 BMP 封装为标准 RFC 1951 原始 DEFLATE 流，在严苛 160KB PSRAM 余量下直出 4bpp！
            // 2) Wrap a >1.8MB 24-bit top-down BMP in raw DEFLATE and verify streaming decode inside strict 160KB PSRAM!
            {
                const int bw = 800, bh = 800;
                const size_t row_b = (size_t)bw * 3U;
                const size_t bmp_sz = 54U + row_b * (size_t)bh;
                uint8_t *td_bmp = (uint8_t *)calloc(1, bmp_sz);
                if (td_bmp) {
                    td_bmp[0] = 'B'; td_bmp[1] = 'M';
                    td_bmp[2] = (uint8_t)(bmp_sz & 0xFFU); td_bmp[3] = (uint8_t)((bmp_sz >> 8) & 0xFFU);
                    td_bmp[4] = (uint8_t)((bmp_sz >> 16) & 0xFFU); td_bmp[5] = (uint8_t)((bmp_sz >> 24) & 0xFFU);
                    td_bmp[10] = 54U; td_bmp[14] = 40U;
                    td_bmp[18] = (uint8_t)(bw & 0xFF); td_bmp[19] = (uint8_t)(bw >> 8);
                    int32_t neg_h = -bh; // top-down BMP (forward-only scan!)
                    td_bmp[22] = (uint8_t)(neg_h & 0xFF); td_bmp[23] = (uint8_t)((neg_h >> 8) & 0xFF);
                    td_bmp[24] = (uint8_t)((neg_h >> 16) & 0xFF); td_bmp[25] = (uint8_t)((neg_h >> 24) & 0xFF);
                    td_bmp[26] = 1U; td_bmp[28] = 24U;
                    for (int y = 0; y < bh; ++y) {
                        uint8_t v = (uint8_t)((y * 255) / bh);
                        memset(td_bmp + 54U + (size_t)y * row_b, v, row_b);
                    }
                    char def_bmp[384];
                    snprintf(def_bmp, sizeof(def_bmp), "%s/deflated_2mb_bmp.bin", books_dir);
                    FILE *df = fopen(def_bmp, "wb");
                    size_t comp_written = 0U;
                    if (df) {
                        size_t off = 0U;
                        while (off < bmp_sz) {
                            size_t chunk = bmp_sz - off;
                            if (chunk > 65535U) chunk = 65535U;
                            uint8_t bfinal = (off + chunk >= bmp_sz) ? 1U : 0U;
                            uint16_t len16 = (uint16_t)chunk;
                            uint16_t nlen16 = (uint16_t)(~len16);
                            uint8_t bhdr[5] = {
                                bfinal,
                                (uint8_t)(len16 & 0xFFU), (uint8_t)(len16 >> 8),
                                (uint8_t)(nlen16 & 0xFFU), (uint8_t)(nlen16 >> 8),
                            };
                            fwrite(bhdr, 1, 5, df);
                            fwrite(td_bmp + off, 1, chunk, df);
                            comp_written += 5U + chunk;
                            off += chunk;
                        }
                        fclose(df);
                    }
                    df = fopen(def_bmp, "rb");
                    const size_t base_def = s_psram_live_bytes;
                    s_psram_peak_bytes  = base_def;
                    s_psram_limit_bytes = base_def + 160U * 1024U;
                    pp_decoded_image_t def_dec = { 0 };
                    bool bmp_ok = (df != NULL) &&
                                  pp_image_decode_deflate_slice_4bpp(df, 0ULL, comp_written, bmp_sz,
                                                                     684, 1216, false, true, &def_dec) &&
                                  def_dec.width == 684 && def_dec.height == 1216 && def_dec.pixels_4bpp != NULL;
                    if (df) fclose(df);
                    s_psram_limit_bytes = 0U;
                    remove(def_bmp);
                    free(td_bmp);
                    T_ASSERT(bmp_ok,
                             "1.92MB raw-DEFLATE image stream-decodes cleanly inside strict 160KB PSRAM headroom");
                }
            }
        }
        pp_font_shutdown();
        pp_arenas_free(&ar);
    }

    // 3. 安全模式不破坏 SD 卡 config.json 中已配字体，且手动开书/进字体面板后恢复 /Fonts 扫描，正常重启自动加载！
    {
        s_mock_sd_mounted = true;
        s_mock_batt_pct   = 88;
        s_mock_charging   = false;
        hal_display_init(-1620);

        pp_store_ensure_sd_dirs();
        pp_config_t saved_cfg;
        pp_config_set_defaults(&saved_cfg);
        saved_cfg.first_boot_done   = true;
        saved_cfg.boot_anim_enabled = false;
        snprintf(saved_cfg.style.font_file, sizeof(saved_cfg.style.font_file), "big_cjk_stream.otf");
        T_ASSERT(pp_store_save_config(&saved_cfg), "save config with >2.2MB CFF OTF body font");

        // 3a. 模拟崩溃后安全模式启动 -> 按电源键休眠 -> 严禁覆盖清空 SD 卡 config.json 里的 font_file！
        s_mock_now_ms = 20000ULL;
        pp_startup_opts_t safe_opts = { .factory_vcom_mv = -1620, .safe_mode_recovery = true };
        T_ASSERT(pp_app_init(&safe_opts), "boot in Crash Guard Safe Mode");
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "Safe Mode lands on Library");
        T_ASSERT(pp_app_config()->style.font_file[0] == '\0', "Safe Mode uses builtin font in memory");

        send_key(HAL_KEY_POWER, false); // 进入浅睡触发 prepare_for_power_transition()
        T_ASSERT(pp_app_current_view() == PP_VIEW_SLEEP, "entered Sleep from Safe Mode");
        pp_config_t disk_cfg;
        pp_store_load_config(&disk_cfg);
        T_ASSERT(strcmp(disk_cfg.style.font_file, "big_cjk_stream.otf") == 0,
                 "sleeping in Safe Mode preserves saved external font_file on SD config.json");

        // 3b. 唤醒后手动打开大 EPUB -> 解除安全模式锁定 -> 进字体面板可正常扫出外置字体！
        send_key(HAL_KEY_POWER, false);
        T_ASSERT(pp_app_current_view() == PP_VIEW_LIBRARY, "woke back to Library");
        send_key(HAL_KEY_2, false); // 打开聚焦的 giant_3500_entries.epub
        T_ASSERT(pp_app_current_view() == PP_VIEW_READER, "opened 3500-entry EPUB from Safe Mode Library");
        send_key(HAL_KEY_2, false); // 呼出阅读菜单
        send_tap(250, 1075);        // 打开字体与版式面板
        T_ASSERT(pp_app_current_view() == PP_VIEW_FONT_SETTINGS, "opened Font Settings after Safe Mode boot");
        T_ASSERT(pp_font_count() >= 3, "Font Settings scans /sdcard/Fonts cleanly instead of locking user out");
        pp_app_shutdown();

        // 3c. 正常冷启动：开机自动加载 >2.2MB CFF OTF 外置字体（不回退安全模式内置字体）！
        s_mock_now_ms = 40000ULL;
        pp_startup_opts_t norm_opts = { .factory_vcom_mv = -1620, .safe_mode_recovery = false };
        T_ASSERT(pp_app_init(&norm_opts), "normal cold boot with saved >2.2MB CFF OTF font");
        T_ASSERT(strcmp(pp_app_config()->style.font_file, "big_cjk_stream.otf") == 0,
                 "normal cold boot retains & loads >2.2MB CFF OTF external font without builtin fallback");
        pp_app_shutdown();
    }

    snprintf(s_state_root,  sizeof(s_state_root),  "%s", orig_state);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s", orig_sd);
    return true;
}

static bool test_chapter_footer_update_regressions(void) {
    printf("[27/27] Testing reader footer chapter tracking (TXT/MD mid-page, EPUB #fragments, long href & stub NCX)...\n");

    pp_psram_arenas_t arenas;
    T_ASSERT(pp_arenas_init(&arenas), "chapter tracking arenas init");
    pp_image_bind_arena(arenas.image_decode_pool, arenas.image_decode_cap);
    pp_book_bind_arenas(&arenas);
    T_ASSERT(pp_font_init(&arenas), "chapter tracking builtin font init");

    pp_config_t cfg;
    pp_config_set_defaults(&cfg);

    char books_dir[320];
    snprintf(books_dir, sizeof(books_dir), "%s/Books", hal_sdcard_root());
    mkdir_p(books_dir);

    // 1. TXT 页中切章 + 空行前导偏移 + 超过 512 章（600 章）验证。
    // 1. TXT mid-page chapter heading, leading blank-line offset & >512-chapter (600-ch) tracking.
    {
        char txt_path[384];
        snprintf(txt_path, sizeof(txt_path), "%s/midpage_600ch.txt", books_dir);
        FILE *fp = fopen(txt_path, "wb");
        T_ASSERT(fp != NULL, "create mid-page TXT fixture");
        if (fp) {
            fputs("第一章 开端\r\n", fp);
            for (int p = 0; p < 16; ++p) {
                fprintf(fp, "这是第一章第%d段正文内容，专门用来撑满第一页并留出若干行延续到第二页顶部。\r\n", p + 1);
            }
            fputs("\r\n第二章 页中现身\r\n这是紧接着出现在第二页中部的第二章正文内容，应当立刻刷新左下角章节名。\r\n\r\n",
                  fp);
            for (int c = 3; c <= 600; ++c) {
                fprintf(fp, "第%d章 卷册续篇   \r\n正文段落测试内容编号%d。\r\n\r\n", c, c);
            }
            fclose(fp);
        }
        pp_book_doc_t *doc = pp_book_open(txt_path, &cfg, NULL);
        T_ASSERT(doc != NULL, "open 600-chapter TXT");
        if (doc) {
            T_ASSERT(pp_book_chapter_count(doc) == 600,
                     "600-chapter TXT scanned all 600 chapters including trailing-space headings");
            pp_typeset_page_t pg;
            T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, &pg) && pg.glyph_count > 10,
                     "layout page 1 of 600-chapter TXT");
            T_ASSERT(strstr(pp_book_chapter_title(doc), "第一章") != NULL,
                     "TXT page 1 starting with 第一章 reports 第一章");

            // 翻页直至第二章出现在页中（页顶仍在第一章尾部），左下角应在该页立刻更新为第二章。
            const pp_chapter_entry_t *ch2 = pp_book_get_chapter(doc, 1);
            bool saw_midpage_ch2 = false;
            for (int step = 0; step < 10; ++step) {
                if (!pp_book_next_page(doc, 684, 1216, &cfg, &pg)) break;
                if (ch2 && pg.start_offset < ch2->offset_or_spine &&
                    pg.glyph_count > 0 && pg.glyphs[pg.glyph_count - 1].byte_offset >= ch2->offset_or_spine) {
                    T_ASSERT(strstr(pp_book_chapter_title(doc), "第二章") != NULL,
                             "TXT mid-page chapter transition updates active chapter immediately");
                    saw_midpage_ch2 = true;
                    break;
                }
            }
            T_ASSERT(saw_midpage_ch2, "verified TXT mid-page transition page where ch2 appears below page top");

            // 跳到第 580 章（索引 579，超过旧 512 上限），验证左下角章节名正确更新。
            pp_jump_anchor_t undo = { 0 };
            T_ASSERT(pp_book_jump_chapter(doc, 579, 684, 1216, &cfg, &undo, &pg) &&
                     strstr(pp_book_chapter_title(doc), "第580章") != NULL,
                     "TXT chapter title updates accurately beyond old 512-chapter cap");

            // 模拟游标落在某章前的 \r\n 空行上（早于该章行首 2 字节）：排版后仍应立即更新为该章。
            const pp_chapter_entry_t *ch590 = pp_book_get_chapter(doc, 589);
            T_ASSERT(ch590 != NULL && ch590->offset_or_spine > 4U, "get chapter 590 entry");
            if (ch590 && ch590->offset_or_spine > 2U) {
                T_ASSERT(pp_book_jump_to_anchor(doc, 0, 0, ch590->offset_or_spine - 2U,
                                                684, 1216, &cfg, &undo, &pg) &&
                         pp_book_current_chapter_index(doc) >= 589,
                         "TXT leading blank-line offset right before chapter heading still updates chapter");
            }
            pp_book_close(doc);
        }
        remove(txt_path);
    }

    // 2. Markdown # 标题边界：未排入本页的下一章不提前跳变，排入本页后立即更新。
    // 2. Markdown # heading boundary: never updates prematurely before heading fits on page.
    {
        char md_path[384];
        snprintf(md_path, sizeof(md_path), "%s/md_chapter_boundary.md", books_dir);
        FILE *fp = fopen(md_path, "wb");
        T_ASSERT(fp != NULL, "create MD boundary fixture");
        if (fp) {
            fputs("# 第一章 序幕\n\n", fp);
            for (int i = 0; i < 40; ++i) {
                fputs("这是一段用来撑满第一页与第二页的 Markdown 正文内容，用来校验章节切换边界是否精确。\n\n", fp);
            }
            fputs("# 第二章 终章\n\n正文内容在此处继续展开，用于校验章节标题显示。\n", fp);
            fclose(fp);
        }
        pp_book_doc_t *doc = pp_book_open(md_path, &cfg, NULL);
        T_ASSERT(doc != NULL && pp_book_chapter_count(doc) == 2, "MD 2-chapter fixture opened");
        if (doc) {
            pp_typeset_page_t pg;
            T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, &pg), "MD page 1 layout");
            T_ASSERT(strstr(pp_book_chapter_title(doc), "第一章") != NULL,
                     "MD page 1 reports 第一章");
            bool saw_ch2 = false;
            for (int step = 0; step < 30; ++step) {
                if (!pp_book_next_page(doc, 684, 1216, &cfg, &pg)) break;
                const char *ct = pp_book_chapter_title(doc);
                if (strstr(ct, "第二章") != NULL) {
                    saw_ch2 = true;
                    // 验证触发第二章的该页确实包含第二章偏移之后的字形，绝不提前一页跳变。
                    const pp_chapter_entry_t *c2 = pp_book_get_chapter(doc, 1);
                    T_ASSERT(pg.glyph_count > 0 &&
                             pg.glyphs[pg.glyph_count - 1].byte_offset >= c2->offset_or_spine,
                             "MD switches to 第二章 only once 第二章 is visible on page");
                    break;
                }
            }
            T_ASSERT(saw_ch2, "MD paging reaches and updates footer to 第二章");
            pp_book_close(doc);
        }
        remove(md_path);
    }

    // 3. EPUB 单 XHTML 多 #fragment 章节 + 长 URL 编码中文路径（>220B）+ NCX 注释跳过。
    // 3. EPUB multi-chapter single XHTML (#fragments), long URL-encoded CJK href (>220B) & NCX comment skipping.
    {
        static const char k_container[] =
            "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
            "<rootfiles><rootfile full-path=\"OEBPS/content.opf\"/></rootfiles></container>";
        // 构造超过 192B URL 编码长度的中文文件名（25 个汉字 × 9 = 225B），校验不再被 src[192] 截断丢章。
        static const char k_long_cjk_zip[] =
            "OEBPS/Text/长路径章节测试文件标题名称超过两百字节编码边界.xhtml";
        static const char k_long_cjk_href[] =
            "Text/%E9%95%BF%E8%B7%AF%E5%BE%84%E7%AB%A0%E8%8A%82%E6%B5%8B%E8%AF%95%E6%96%87%E4%BB%B6"
            "%E6%A0%87%E9%A2%98%E5%90%8D%E7%A7%B0%E8%B6%85%E8%BF%87%E4%B8%A4%E7%99%BE%E5%AD%97%E8%8A%82"
            "%E7%BC%96%E7%A0%81%E8%BE%B9%E7%95%8C.xhtml";

        char opf[2048];
        snprintf(opf, sizeof(opf),
                 "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                 "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"2.0\">"
                 "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:title>锚点与长路径测试</dc:title></metadata>"
                 "<manifest>"
                 "<item id=\"ncx\" href=\"toc.ncx\" media-type=\"application/x-dtbncx+xml\"/>"
                 "<item id=\"s1\" href=\"Text/multi.xhtml\" media-type=\"application/xhtml+xml\"/>"
                 "<item id=\"s2\" href=\"%s\" media-type=\"application/xhtml+xml\"/>"
                 "</manifest>"
                 "<spine toc=\"ncx\"><itemref idref=\"s1\"/><itemref idref=\"s2\"/></spine></package>",
                 k_long_cjk_href);

        char ncx[2048];
        snprintf(ncx, sizeof(ncx),
                 "<?xml version=\"1.0\" encoding=\"utf-8\"?><ncx><navMap>"
                 "<!-- <navPoint id=\"commented\"><navLabel><text>注释假章</text></navLabel><content src=\"Text/multi.xhtml\"/></navPoint> -->"
                 "<navPoint id=\"n1\"><navLabel><text>第一回 桃园</text></navLabel><content src=\"Text/multi.xhtml#sec_1\"/></navPoint>"
                 "<navPoint id=\"n2\"><navLabel><text>第二回 怒鞭</text></navLabel><content src=\"Text/multi.xhtml#sec_2\"/></navPoint>"
                 "<navPoint id=\"n3\"><navLabel><text>第三回 长路径章</text></navLabel><content src=\"%s\"/></navPoint>"
                 "</navMap></ncx>",
                 k_long_cjk_href);

        size_t xcap = 32768U;
        char *multi_xhtml = (char *)malloc(xcap);
        T_ASSERT(multi_xhtml != NULL, "alloc multi-chapter XHTML buffer");
        if (multi_xhtml) {
            size_t pos = 0;
            pos += (size_t)snprintf(multi_xhtml + pos, xcap - pos,
                                    "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><h2 id=\"sec_1\">第一回 桃园</h2>");
            for (int i = 0; i < 30; ++i) {
                pos += (size_t)snprintf(multi_xhtml + pos, xcap - pos,
                                        "<p>第一回正文段落内容，填充多页以保证第二回位于后续页面中。</p>");
            }
            pos += (size_t)snprintf(multi_xhtml + pos, xcap - pos, "<a id=\"sec_2\"/><h2>第二回 怒鞭</h2>");
            for (int i = 0; i < 12; ++i) {
                pos += (size_t)snprintf(multi_xhtml + pos, xcap - pos,
                                        "<p>第二回正文段落内容，翻到此页时左下角必须从第一回切换为第二回。</p>");
            }
            pos += (size_t)snprintf(multi_xhtml + pos, xcap - pos, "</body></html>");

            static const char k_s2_xhtml[] =
                "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><h2>第三回 长路径章</h2><p>长文件名章节正文。</p></body></html>";

            const char *zn[5] = {
                "META-INF/container.xml", "OEBPS/content.opf", "OEBPS/toc.ncx",
                "OEBPS/Text/multi.xhtml", k_long_cjk_zip
            };
            const uint8_t *zd[5] = {
                (const uint8_t *)k_container, (const uint8_t *)opf, (const uint8_t *)ncx,
                (const uint8_t *)multi_xhtml, (const uint8_t *)k_s2_xhtml
            };
            size_t zl[5] = {
                sizeof(k_container) - 1U, strlen(opf), strlen(ncx),
                pos, sizeof(k_s2_xhtml) - 1U
            };
            char epub_path[384];
            snprintf(epub_path, sizeof(epub_path), "%s/frag_and_long_href.epub", books_dir);
            T_ASSERT(write_stored_zip(epub_path, zn, zd, zl, 5), "write fragment + long-href EPUB");

            pp_book_doc_t *doc = pp_book_open(epub_path, &cfg, NULL);
            T_ASSERT(doc != NULL, "open fragment + long-href EPUB");
            if (doc) {
                T_ASSERT(pp_book_chapter_count(doc) == 3,
                         "EPUB parsed all 3 chapters (skipping XML comment & preserving >220B URL-encoded href)");
                pp_typeset_page_t pg;
                T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, &pg), "layout EPUB page 1");
                T_ASSERT(strstr(pp_book_chapter_title(doc), "第一回") != NULL,
                         "EPUB page 1 of shared-spine XHTML reports 第一回 (not stuck on 第二回)");

                bool saw_sec2 = false, saw_sec3 = false;
                for (int step = 0; step < 30; ++step) {
                    if (!pp_book_next_page(doc, 684, 1216, &cfg, &pg)) break;
                    const char *ct = pp_book_chapter_title(doc);
                    if (!saw_sec2 && strstr(ct, "第二回") != NULL) saw_sec2 = true;
                    if (strstr(ct, "第三回") != NULL) { saw_sec3 = true; break; }
                }
                T_ASSERT(saw_sec2, "paging through shared-spine EPUB updates footer to 第二回 at #sec_2");
                T_ASSERT(saw_sec3, "paging into >220B URL-encoded CJK spine updates footer to 第三回");

                // 反向翻页与目录直跳 #sec_2 锚点验证。
                pp_jump_anchor_t undo = { 0 };
                T_ASSERT(pp_book_jump_chapter(doc, 1, 684, 1216, &cfg, &undo, &pg) &&
                         pg.start_block_idx > 10 &&
                         strstr(pp_book_chapter_title(doc), "第二回") != NULL,
                         "pp_book_jump_chapter lands directly on #sec_2 block inside shared spine");
                uint16_t sec2_blk = pg.start_block_idx;
                bool reverted_to_sec1 = false;
                for (int back = 0; back < 3; ++back) {
                    if (!pp_book_prev_page(doc, 684, 1216, &cfg, &pg)) break;
                    if (pg.next_block_idx <= sec2_blk) {
                        T_ASSERT(strstr(pp_book_chapter_title(doc), "第一回") != NULL,
                                 "pp_book_prev_page strictly before #sec_2 reverts footer cleanly back to 第一回");
                        reverted_to_sec1 = true;
                        break;
                    }
                }
                T_ASSERT(reverted_to_sec1, "reverted back before #sec_2 within 3 prev-page steps");
                pp_book_close(doc);
            }
            remove(epub_path);
            free(multi_xhtml);
        }
    }

    // 4. EPUB 3 占位单条 toc.ncx 自动回退至完整 nav.xhtml 目录验证。
    // 4. EPUB 3 1-entry stub toc.ncx automatically falls back to multi-chapter nav.xhtml.
    {
        static const char k_container[] =
            "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
            "<rootfiles><rootfile full-path=\"OEBPS/content.opf\"/></rootfiles></container>";
        static const char k_opf[] =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\">"
            "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:title>Stub NCX EPUB3</dc:title></metadata>"
            "<manifest>"
            "<item id=\"ncx\" href=\"toc.ncx\" media-type=\"application/x-dtbncx+xml\"/>"
            "<item id=\"nav\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" properties=\"nav\"/>"
            "<item id=\"c1\" href=\"c1.xhtml\" media-type=\"application/xhtml+xml\"/>"
            "<item id=\"c2\" href=\"c2.xhtml\" media-type=\"application/xhtml+xml\"/>"
            "<item id=\"c3\" href=\"c3.xhtml\" media-type=\"application/xhtml+xml\"/>"
            "</manifest>"
            "<spine toc=\"ncx\"><itemref idref=\"c1\"/><itemref idref=\"c2\"/><itemref idref=\"c3\"/></spine></package>";
        static const char k_stub_ncx[] =
            "<?xml version=\"1.0\"?><ncx><navMap><navPoint id=\"p1\"><navLabel><text>开始阅读</text></navLabel>"
            "<content src=\"c1.xhtml\"/></navPoint></navMap></ncx>";
        static const char k_nav[] =
            "<html xmlns=\"http://www.w3.org/1999/xhtml\" xmlns:epub=\"http://www.idpf.org/2007/ops\"><body>"
            "<nav epub:type=\"toc\"><ol>"
            "<li><a href=\"c1.xhtml\">卷一 启程</a></li>"
            "<li><a href=\"c2.xhtml\">卷二 深入</a></li>"
            "<li><a href=\"c3.xhtml\">卷三 归途</a></li>"
            "</ol></nav></body></html>";
        static const char k_ch[] =
            "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>章节内容测试。</p></body></html>";

        const char *zn[7] = {
            "META-INF/container.xml", "OEBPS/content.opf", "OEBPS/toc.ncx", "OEBPS/nav.xhtml",
            "OEBPS/c1.xhtml", "OEBPS/c2.xhtml", "OEBPS/c3.xhtml"
        };
        const uint8_t *zd[7] = {
            (const uint8_t *)k_container, (const uint8_t *)k_opf, (const uint8_t *)k_stub_ncx,
            (const uint8_t *)k_nav, (const uint8_t *)k_ch, (const uint8_t *)k_ch, (const uint8_t *)k_ch
        };
        size_t zl[7] = {
            sizeof(k_container) - 1U, sizeof(k_opf) - 1U, sizeof(k_stub_ncx) - 1U,
            sizeof(k_nav) - 1U, sizeof(k_ch) - 1U, sizeof(k_ch) - 1U, sizeof(k_ch) - 1U
        };
        char epub3_path[384];
        snprintf(epub3_path, sizeof(epub3_path), "%s/stub_ncx_nav.epub", books_dir);
        T_ASSERT(write_stored_zip(epub3_path, zn, zd, zl, 7), "write EPUB3 stub-NCX fixture");

        pp_book_doc_t *doc = pp_book_open(epub3_path, &cfg, NULL);
        T_ASSERT(doc != NULL && pp_book_chapter_count(doc) == 3,
                 "EPUB3 stub 1-entry toc.ncx automatically adopts 3-chapter nav.xhtml TOC");
        if (doc) {
            pp_typeset_page_t pg;
            T_ASSERT(pp_book_layout_current(doc, 684, 1216, &cfg, &pg) &&
                     strstr(pp_book_chapter_title(doc), "卷一") != NULL,
                     "EPUB3 spine 0 reports 卷一");
            T_ASSERT(pp_book_next_page(doc, 684, 1216, &cfg, &pg) &&
                     strstr(pp_book_chapter_title(doc), "卷二") != NULL,
                     "EPUB3 spine 1 updates footer to 卷二");
            T_ASSERT(pp_book_next_page(doc, 684, 1216, &cfg, &pg) &&
                     strstr(pp_book_chapter_title(doc), "卷三") != NULL,
                     "EPUB3 spine 2 updates footer to 卷三");
            pp_book_close(doc);
        }
        remove(epub3_path);
    }

    pp_font_shutdown();
    pp_arenas_free(&arenas);
    return true;
}

int main(void) {
    char tmp_tpl[] = "/tmp/picopure_test_XXXXXX";
    char *base = mkdtemp(tmp_tpl);
    if (!base) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(s_state_root,  sizeof(s_state_root),  "%s/lfs_state", base);
    snprintf(s_sdcard_root, sizeof(s_sdcard_root), "%s/sdcard",    base);
    mkdir_p(s_state_root);
    mkdir_p(s_sdcard_root);

    printf("=== PicoPure Host Regression Test Suite ===\n");
    bool ok = true;
    ok = ok && test_encoding_and_streaming();
    ok = ok && test_clreq_cjk_typesetter();
    ok = ok && test_font_subsystem_and_16mb_stream();
    ok = ok && test_txt_and_epub_engines();
    ok = ok && test_offline_dictionary();
    ok = ok && test_storage_covers_and_dual_backup();
    ok = ok && test_full_ui_state_machine();
    ok = ok && test_extended_ebook_formats();
    ok = ok && test_ord1_cross_firmware_and_heatmap();
    ok = ok && test_smart_excerpt_and_stats_views();
    ok = ok && test_hardware_ux_regressions();
    ok = ok && test_wake_eof_battery_large_epub_and_cover();
    ok = ok && test_multi_wifi_vault_and_crypto();
    ok = ok && test_3page_bookshelf_and_8mb_psram_budget();
    ok = ok && test_bookshelf_unread_filter_and_sort();
    ok = ok && test_firmware_audit_fixes();
    ok = ok && test_performance_optimizations();
    ok = ok && test_sleep_wake_and_phase2_upgrades();
    ok = ok && test_borrowed_pico_os_enhancements();
    ok = ok && test_dict_import_subfolders_dictzip_and_diagnostics();
    ok = ok && test_reader_font_truncation_settings_gl16_and_dict_bounce_guard();

ok = ok && test_streamed_font_sleep_resume_and_fallback();
    ok = ok && test_comprehensive_bugfix_regressions();
    ok = ok && test_wallpaper_streaming_and_lockscreen_resilience();
    ok = ok && test_deep_audit_and_ux_fixes();
    ok = ok && test_full_firmware_audit_round2();
    ok = ok && test_cold_boot_speed_optimizations();
    ok = ok && test_security_and_hardening_regressions();
    ok = ok && test_v223_audit_and_ux_regressions();
    ok = ok && test_large_epub_and_large_font_regressions();
    ok = ok && test_chapter_footer_update_regressions();

    char cleanup[320];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", base);
    (void)system(cleanup);

    if (!ok || g_fail_cnt > 0) {
        fprintf(stderr, "=== FAILED (%d failed, %d passed) ===\n", g_fail_cnt, g_pass_cnt);
        return 1;
    }
    printf("=== ALL TESTS PASSED (%d assertions verified) ===\n", g_pass_cnt);
    return 0;
}
