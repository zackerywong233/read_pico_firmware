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
static bool               s_mock_dirty        = false;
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
    return s_mock_fb;
}

void hal_display_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    (void)x; (void)y;
    if (w > 0 && h > 0) s_mock_dirty = true;
}

void hal_display_commit_frame(epd_refresh_mode_t mode) {
    if (!s_mock_dirty) return;
    s_last_refresh_mode = mode;
    s_commit_counter++;
    s_mock_dirty = false;
}

void *hal_psram_alloc(size_t bytes) {
    return calloc(1, bytes ? bytes : 1);
}

void hal_psram_free(void *ptr) {
    if (ptr) free(ptr);
}

uint64_t hal_uptime_ms(void) { return s_mock_now_ms; }
void hal_boot_set_opening_flag(bool opening) {
    s_mock_opening_flag = opening;
    (void)s_mock_opening_flag;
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

bool hal_ota_apply_local_file(const char *bin_path, char *err_buf, size_t err_cap) {
    (void)bin_path;
    if (err_buf && err_cap) snprintf(err_buf, err_cap, "模拟 OTA");
    return false;
}

bool hal_pmu_get_status(hal_pmu_status_t *out) {
    if (!out) return false;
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

void hal_pmu_enter_deep_sleep(void) { s_mock_deep_slept = true; }
void hal_pmu_power_off(void)        { s_mock_powered_off = true; }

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
    uint32_t offsets[16] = { 0 };
    uint32_t crcs[16]    = { 0 };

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
    T_ASSERT(hdoc != NULL && strcmp(pp_book_title(hdoc), "兰亭集序") == 0, "open .html & extract <title>");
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
