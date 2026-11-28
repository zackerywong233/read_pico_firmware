/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：墨简 (PicoPure) 四主视图像素级绘制、四向横竖屏按键重映射、合并帧刷屏与异常守护状态机。
 *
 * English: Pixel-accurate rendering of PicoPure's four primary views, 4-way
 * orientation key remapping, Coalesced Paint refresh scheduling, Crash Guard
 * safe-mode recovery, and 3% critical low-battery dual-backup cutoff.
 *
 * 冻结：严守 02-ui-and-interaction-spec.md 视觉令牌、按键全局矩阵与单帧脏区提交规范。
 * Frozen: Strictly adhere to the visual tokens, key matrix, and single-commit
 * Coalesced Paint rules defined in 02-ui-and-interaction-spec.md.
 */

#include "pp_app.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "pp_canvas.h"
#include "pp_encoding.h"
#include "pp_font.h"
#include "pp_image.h"
#include "pp_qrcode.h"

#define MAX_LIB_ITEMS 128

typedef struct {
    char     name[PP_MAX_NAME];        ///< 原始文件或文件夹名 / File or folder name
    char     display[PP_MAX_NAME];     ///< 展示名称（EPUB 真实中文书名） / Display title
    char     full_path[PP_MAX_PATH];
    bool     is_dir;
    bool     is_builtin;
    uint32_t sub_count;                ///< 文件夹内书籍数 / Book count inside folder
    uint32_t crc32;
    uint32_t read_min;                 ///< 累计阅读分钟数 / Cumulative reading minutes
    char     fmt_code[12];             ///< 格式标签 / Format code
    uint8_t  progress_pct;
    bool     has_progress;
} lib_item_t;

typedef struct {
    pp_psram_arenas_t   arenas;
    pp_config_t         cfg;
    pp_reader_style_t   pending_style; ///< 字体面板局部预览缓冲，退出才重排 / Pending font panel style
    bool                pending_relayout;
    pp_view_t           view;
    pp_view_t           prev_view_before_sleep;
    pp_view_t           settings_return_view;
    pp_view_t           stats_return_view;
    int16_t             vcom_mv;

    // 书架与目录状态
    char                cur_rel_dir[PP_MAX_PATH]; // "" 表示根 /Books
    lib_item_t          lib_items[MAX_LIB_ITEMS];
    int                 lib_count;
    int                 lib_focus_idx;
    int                 lib_page;
    pp_reading_anchor_t resume_anchor;
    bool                has_resume_card;
    bool                empty_sd_card;
    char                banner_msg[128];

    // 阅读器会话状态与时长累加器
    pp_book_doc_t      *doc;
    pp_typeset_page_t   cur_page;
    uint8_t             underline_mask[PP_PAGE_MAX_GLYPHS];
    pp_jump_anchor_t    jump_undo;
    uint16_t            flips_since_gc16;
    bool                show_onboarding;
    char                toast_msg[96];
    uint64_t            toast_expire_ms;
    uint64_t            read_tick_ms;
    uint64_t            unsaved_read_ms;
    uint32_t            unsaved_pages;

    // 脚注、离线词典、智能选句摘录与看图灯箱状态
    char                active_footnote[512];
    pp_dict_result_t    dict_res;
    int                 exc_sel_start;
    int                 exc_sel_end;
    uint16_t            lightbox_zip_idx;
    char                lightbox_caption[128];
    bool                lightbox_zoom_2x;

    // 阅读记录、26周热力图与摘录簿面板状态
    uint8_t             stats_tab; // 0: 阅读记录与热力图, 1: 金句摘录簿
    int                 excerpt_page;
    int                 excerpt_count;
    pp_excerpt_t        excerpt_list[PP_MAX_PAGE_EXCERPTS];
    pp_stats_overview_t stats_ov;

    // 面板与目录分页状态
    uint8_t             font_panel_tab; // 0: 字体与黑度, 1: 间距与预设
    uint8_t             font_focus_row;
    int                 selected_font_idx;
    int                 toc_focus_idx;
    uint8_t             setting_focus_idx;

    // 无线传书状态
    char                wifi_ssid[64];
    char                wifi_pwd[64];
    char                wifi_url[96];
    bool                wifi_is_sta;
    uint32_t            wifi_remain_sec;
    char                wifi_status_line[128];

    // 电源、自动休眠与开机 Crash Guard 计时
    hal_pmu_status_t    pmu;
    uint64_t            last_activity_ms;
    uint64_t            opening_guard_clear_ms;
    bool                opening_guard_active;

    // 驻留 PSRAM 的共享复用工作缓冲（彻底消除主任务栈上数 KB 临时数组）
    // Reusable PSRAM scratch buffers to keep multi-KB arrays off the main task stack
    char                scratch_page_utf8[4096];
    uint16_t            scratch_byte_to_glyph[4096];
    char                scratch_clean_needle[512];
    uint8_t             scratch_cover_4bpp[PP_COVER_THUMB_BYTES];
} pp_app_state_t;

static pp_app_state_t *s_app_ptr = NULL;
#define s_app (*s_app_ptr)

/* ---- 方向与按键智能镜像映射辅助 / Orientation & Smart Key Remapping ---- */

static bool is_book_file(const char *name) {
    return pp_book_is_supported_file(name);
}

// 180° 竖屏左手倒握时，左右翻页方向镜像；90° 横屏右握柄时物理最上方为 KEY3，映射为上一页。
// Remap physical KEY1/KEY3 into logical Prev (-1) / Next (+1) matching ergonomic hand posture.
static int map_key_to_step(uint8_t key_id) {
    if (key_id != HAL_KEY_1 && key_id != HAL_KEY_3) return 0;
    int raw = (key_id == HAL_KEY_1) ? -1 : 1;
    if (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L ||
        s_app.cfg.orientation == EPD_ORIENT_90_LANDSCAPE_R) {
        return -raw;
    }
    return raw;
}

static const char *orientation_label(epd_orientation_t o) {
    switch (o) {
        case EPD_ORIENT_0_PORTRAIT:      return "0°竖屏右手";
        case EPD_ORIENT_90_LANDSCAPE_R:  return "90°横屏右柄";
        case EPD_ORIENT_180_PORTRAIT_L:  return "180°竖屏左手";
        case EPD_ORIENT_270_LANDSCAPE_L: return "270°横屏左柄";
        default:                         return "0°竖屏右手";
    }
}

static void refresh_pmu_snapshot(void) {
    if (!hal_pmu_get_status(&s_app.pmu)) {
        s_app.pmu.battery_percent = 88;
        s_app.pmu.battery_mv      = 4020;
        s_app.pmu.vcom_mv         = s_app.vcom_mv ? s_app.vcom_mv : -1620;
        s_app.pmu.ambient_temp_c  = 25;
        s_app.pmu.hour            = 14;
        s_app.pmu.minute          = 30;
    }
    if (s_app.vcom_mv == 0 && s_app.pmu.vcom_mv != 0) {
        s_app.vcom_mv = s_app.pmu.vcom_mv;
    }
}

/* ---- 书架扫描（含空卡识别、无卡内置微书兜底与 EPUB 真书名提取） ---- */
/* ---- Bookshelf Directory Scanner (Empty-Card Onboarding & Built-in Guide) ---- */

static uint32_t count_books_in_folder(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    uint32_t cnt = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (is_book_file(e->d_name)) cnt++;
    }
    closedir(d);
    return cnt;
}

static int cmp_lib_items(const void *a, const void *b) {
    const lib_item_t *ia = (const lib_item_t *)a;
    const lib_item_t *ib = (const lib_item_t *)b;
    if (ia->is_dir != ib->is_dir) return ia->is_dir ? -1 : 1;
    if (ia->is_builtin != ib->is_builtin) return ia->is_builtin ? 1 : -1;
    return strcasecmp(ia->display, ib->display);
}

static void scan_library_dir(void) {
    s_app.lib_count     = 0;
    s_app.empty_sd_card = false;
    s_app.has_resume_card = (s_app.cur_rel_dir[0] == '\0') &&
                            pp_store_load_last_session(&s_app.resume_anchor);

    bool sd_ok = hal_storage_is_mounted();
    if (sd_ok) {
        pp_store_ensure_sd_dirs();
        char dir_path[PP_MAX_PATH];
        if (s_app.cur_rel_dir[0]) {
            snprintf(dir_path, sizeof(dir_path), "%s/Books/%s", hal_sdcard_root(), s_app.cur_rel_dir);
        } else {
            snprintf(dir_path, sizeof(dir_path), "%s/Books", hal_sdcard_root());
        }

        DIR *d = opendir(dir_path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL && s_app.lib_count < MAX_LIB_ITEMS - 1) {
                if (ent->d_name[0] == '.') continue;
                char full[PP_MAX_PATH];
                snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
                struct stat st;
                if (stat(full, &st) != 0) continue;

                bool is_dir = S_ISDIR(st.st_mode);
                if (!is_dir && !is_book_file(ent->d_name)) continue;

                lib_item_t *it = &s_app.lib_items[s_app.lib_count++];
                memset(it, 0, sizeof(*it));
                strncpy(it->name, ent->d_name, sizeof(it->name) - 1);
                strncpy(it->display, ent->d_name, sizeof(it->display) - 1);
                strncpy(it->full_path, full, sizeof(it->full_path) - 1);
                it->is_dir = is_dir;

                if (is_dir) {
                    it->sub_count = count_books_in_folder(full);
                } else {
                    pp_book_format_t bfmt = pp_book_detect_format(ent->d_name);
                    strncpy(it->fmt_code, pp_book_format_code(bfmt), sizeof(it->fmt_code) - 1);
                    if (bfmt != PP_FMT_TXT && bfmt != PP_FMT_CBZ && bfmt != PP_FMT_RTF) {
                        char real_t[PP_MAX_NAME] = { 0 }, author[64] = { 0 };
                        if (pp_book_peek_metadata(full, real_t, sizeof(real_t), author, sizeof(author))) {
                            if (author[0]) {
                                snprintf(it->display, sizeof(it->display), "%s · %s", real_t, author);
                            } else {
                                snprintf(it->display, sizeof(it->display), "%s", real_t);
                            }
                        }
                    }
                    it->crc32 = pp_store_book_crc32(full);
                    pp_reading_anchor_t anc;
                    if (pp_store_load_progress_by_path(full, it->crc32, &anc)) {
                        it->has_progress = (anc.progress_pct > 0 || anc.total_read_sec > 0);
                        it->progress_pct = anc.progress_pct;
                        it->read_min     = anc.total_read_sec / 60U;
                    }
                }
            }
            closedir(d);
        }
        if (s_app.cur_rel_dir[0] == '\0' && s_app.lib_count == 0) {
            s_app.empty_sd_card = true;
        }
    }

    // 在根目录始终附上内置 LittleFS《墨简·上手手札.epub》（无卡/空卡即开即玩！）。
    // Always include the built-in LittleFS welcome micro-book at the root bookshelf.
    if (s_app.cur_rel_dir[0] == '\0' && s_app.lib_count < MAX_LIB_ITEMS) {
        char guide_path[PP_MAX_PATH];
        snprintf(guide_path, sizeof(guide_path), "%s/welcome_guide.epub", hal_assets_root());
        FILE *fg = fopen(guide_path, "rb");
        if (fg) {
            fclose(fg);
            lib_item_t *it = &s_app.lib_items[s_app.lib_count++];
            memset(it, 0, sizeof(*it));
            strncpy(it->name, "welcome_guide.epub", sizeof(it->name) - 1);
            strncpy(it->display, "墨简·上手手札 (内置微书)", sizeof(it->display) - 1);
            strncpy(it->full_path, guide_path, sizeof(it->full_path) - 1);
            it->is_builtin = true;
            strncpy(it->fmt_code, "EPUB", sizeof(it->fmt_code) - 1);
            it->crc32      = pp_store_book_crc32(guide_path);
            pp_reading_anchor_t anc;
            if (pp_store_load_progress(it->crc32, &anc)) {
                it->has_progress = (anc.progress_pct > 0 || anc.total_read_sec > 0);
                it->progress_pct = anc.progress_pct;
                it->read_min     = anc.total_read_sec / 60U;
            }
        }
    }

    if (s_app.lib_count > 1) {
        qsort(s_app.lib_items, (size_t)s_app.lib_count, sizeof(lib_item_t), cmp_lib_items);
    }
    int total_focusable = s_app.lib_count + (s_app.has_resume_card ? 1 : 0);
    if (s_app.lib_focus_idx >= total_focusable) {
        s_app.lib_focus_idx = 0;
    }
}

static void sync_page_excerpt_underlines(void) {
    memset(s_app.underline_mask, 0, sizeof(s_app.underline_mask));
    if (!s_app.doc || s_app.cur_page.glyph_count == 0) return;

    pp_reading_anchor_t cur_anc;
    pp_book_fill_anchor(s_app.doc, &cur_anc);
    s_app.excerpt_count = pp_store_load_excerpts(cur_anc.book_crc32, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
    if (s_app.excerpt_count <= 0) return;

    // 拼接当前页连续 UTF-8 字符串及每个字节对应的字形下标，精准回显跨行/跨格式句子下划线！
    char *page_utf8         = s_app.scratch_page_utf8;
    uint16_t *byte_to_glyph = s_app.scratch_byte_to_glyph;
    char *clean_n           = s_app.scratch_clean_needle;
    size_t pos = 0;
    for (uint16_t gi = 0; gi < s_app.cur_page.glyph_count && pos + 5 < sizeof(s_app.scratch_page_utf8); ++gi) {
        char tmp[4];
        size_t n = pp_utf8_encode(s_app.cur_page.glyphs[gi].codepoint, tmp);
        for (size_t k = 0; k < n; ++k) {
            page_utf8[pos]     = tmp[k];
            byte_to_glyph[pos] = gi;
            pos++;
        }
    }
    page_utf8[pos] = '\0';

    for (int ei = 0; ei < s_app.excerpt_count; ++ei) {
        const char *needle = s_app.excerpt_list[ei].text;
        if (!needle[0]) continue;
        // 去换行紧凑比对
        size_t cl = 0;
        for (size_t k = 0; needle[k] && cl + 1 < sizeof(s_app.scratch_clean_needle); ++k) {
            if (needle[k] != '\n' && needle[k] != '\r') clean_n[cl++] = needle[k];
        }
        clean_n[cl] = '\0';
        if (cl < 3) continue;

        const char *hit = strstr(page_utf8, clean_n);
        if (hit) {
            size_t b_start = (size_t)(hit - page_utf8);
            size_t b_end   = b_start + cl;
            if (b_end > pos) b_end = pos;
            for (size_t b = b_start; b < b_end; ++b) {
                s_app.underline_mask[byte_to_glyph[b]] = 1U;
            }
        }
    }
}

static void track_reading_activity_delta(uint32_t add_pages) {
    uint64_t now = hal_uptime_ms();
    if (s_app.doc && s_app.view == PP_VIEW_READER && s_app.read_tick_ms > 0 && now > s_app.read_tick_ms) {
        uint64_t dt = now - s_app.read_tick_ms;
        // 仅统计 <= 180 秒的真实活跃阅读间隔，静置忘关屏不虚增时长
        if (dt <= 180000ULL) {
            s_app.unsaved_read_ms += dt;
        }
    }
    s_app.unsaved_pages += add_pages;
    s_app.read_tick_ms = now;
}

static void flush_reading_stats(bool new_session) {
    if (!s_app.doc) return;
    track_reading_activity_delta(0);
    uint32_t add_sec = (uint32_t)(s_app.unsaved_read_ms / 1000ULL);
    uint32_t add_pg  = s_app.unsaved_pages;
    if (add_sec > 0 || add_pg > 0 || new_session) {
        s_app.unsaved_read_ms %= 1000ULL;
        s_app.unsaved_pages = 0;
        refresh_pmu_snapshot();
        pp_reading_anchor_t anc;
        pp_book_fill_anchor(s_app.doc, &anc);
        (void)pp_store_record_reading_activity(&anc, add_sec, add_pg, new_session, &s_app.pmu);
    }
}

static void save_active_book_progress(void) {
    if (!s_app.doc) return;
    flush_reading_stats(false);
    pp_reading_anchor_t anc;
    pp_book_fill_anchor(s_app.doc, &anc);
    (void)pp_store_save_progress(&anc);
}

static bool open_book_at_path(const char *path, bool use_saved_progress) {
    if (!path || !path[0]) return false;

    if (s_app.doc) save_active_book_progress();

    hal_boot_set_opening_flag(true);
    s_app.opening_guard_active   = true;
    s_app.opening_guard_clear_ms = hal_uptime_ms() + 2000ULL;

    pp_reading_anchor_t saved;
    const pp_reading_anchor_t *resume_ptr = NULL;
    if (use_saved_progress) {
        uint32_t crc = pp_store_book_crc32(path);
        if (pp_store_load_progress_by_path(path, crc, &saved)) {
            resume_ptr = &saved;
        }
    }

    pp_book_doc_t *ndoc = pp_book_open(path, &s_app.cfg, resume_ptr);
    if (!ndoc) {
        hal_boot_set_opening_flag(false);
        s_app.opening_guard_active = false;
        return false;
    }

    if (s_app.doc) pp_book_close(s_app.doc);
    s_app.doc              = ndoc;
    s_app.jump_undo.valid  = false;
    s_app.flips_since_gc16 = 0;
    s_app.read_tick_ms     = hal_uptime_ms();
    s_app.unsaved_read_ms  = 0;
    s_app.unsaved_pages    = 0;

    (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                 &s_app.cfg, &s_app.cur_page);
    sync_page_excerpt_underlines();
    flush_reading_stats(true);
    save_active_book_progress();

    if (!s_app.cfg.first_boot_done) {
        s_app.show_onboarding = true;
    }
    s_app.view = PP_VIEW_READER;
    return true;
}

/* ---- 公共 UI 组件：顶栏、按钮、胶囊与底沿 4px 章节微刻度条 ---- */
/* ---- Shared UI Widgets: Topbar, Crisp Button, Capsule & 4px Plato Bar ---- */

static void draw_status_battery(pp_canvas_t *c, int right_x, int y_top, uint8_t px_size) {
    char bat[24];
    bool critical_warn = (!s_app.pmu.is_charging && s_app.pmu.battery_percent <= 10);
    if (s_app.pmu.is_charging) {
        snprintf(bat, sizeof(bat), "⚡%u%%", (unsigned)s_app.pmu.battery_percent);
    } else if (critical_warn) {
        snprintf(bat, sizeof(bat), "⚡%u%%", (unsigned)s_app.pmu.battery_percent);
    } else {
        snprintf(bat, sizeof(bat), "%u%%", (unsigned)s_app.pmu.battery_percent);
    }

    int bw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, px_size, bat);
    if (critical_warn) {
        // 一级低电温和提醒：底栏/顶栏电量反色胶囊，绝不弹窗打断阅读！
        // Level-1 gentle <=10% battery reminder: inverted pill without intrusive dialogs.
        int bx = right_x - bw - 14;
        pp_canvas_fill_rect(c, bx, y_top - 2, bw + 14, px_size + 6, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, px_size, 1, 3, PP_GRAY_WHITE,
                          bx + 7, y_top, bw + 4, bat);
    } else {
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, px_size, 0, 1, PP_GRAY_DARK,
                          right_x - bw, y_top, bw + 4, bat);
    }
}

static void draw_topbar(pp_canvas_t *c, const char *left_title, const char *right_info) {
    const int h = 64;
    pp_canvas_fill_rect(c, 0, 0, c->width, h, PP_GRAY_WHITE);
    pp_canvas_fill_rect(c, 0, h - 2, c->width, 2, PP_GRAY_BLACK);

    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 1, PP_GRAY_BLACK,
                      24, (h - PP_UI_PX_MD) / 2, c->width - 220, left_title);

    if (right_info && right_info[0]) {
        int rw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, right_info);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_DARK,
                          c->width - 24 - rw, (h - PP_UI_PX_BADGE) / 2, rw + 8, right_info);
    } else {
        char clk[16];
        snprintf(clk, sizeof(clk), "%02u:%02u", (unsigned)(s_app.pmu.hour % 24), (unsigned)(s_app.pmu.minute % 60));
        int cw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, clk);
        draw_status_battery(c, c->width - 24, (h - PP_UI_PX_BADGE) / 2, PP_UI_PX_BADGE);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_DARK,
                          c->width - 110 - cw, (h - PP_UI_PX_BADGE) / 2, cw + 6, clk);
    }
}

static void draw_button(pp_canvas_t *c, pp_rect_t r, const char *label, bool inverted) {
    pp_canvas_fill_rect(c, r.x, r.y, r.w, r.h, inverted ? PP_GRAY_BLACK : PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, r.x, r.y, r.w, r.h, 2, PP_GRAY_BLACK);
    int tw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, label);
    int tx = r.x + (r.w - (tw < r.w - 12 ? tw : r.w - 12)) / 2;
    int ty = r.y + (r.h - PP_UI_PX_BADGE) / 2;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, inverted ? 1 : 0, 1,
                      inverted ? PP_GRAY_WHITE : PP_GRAY_BLACK, tx, ty, r.w - 12, label);
}

static bool rect_contains(pp_rect_t r, int x, int y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void draw_wrapped_ui_paragraph(pp_canvas_t *c, pp_font_role_t role, uint8_t fsize,
                                      int x, int y, int max_w, int max_h, int line_h,
                                      const char *utf8) {
    const char *p = utf8;
    int cur_y = y;
    while (*p && cur_y + fsize <= y + max_h) {
        char line_buf[256];
        size_t bpos = 0;
        int w = 0;
        while (*p) {
            const char *prev = p;
            uint32_t cp = pp_utf8_next(&p);
            if (!cp || cp == '\n') break;
            int adv = pp_font_measure_advance(role, fsize, cp);
            if (w + adv > max_w && bpos > 0) {
                p = prev;
                break;
            }
            size_t clen = (size_t)(p - prev);
            if (bpos + clen >= sizeof(line_buf)) break;
            memcpy(line_buf + bpos, prev, clen);
            bpos += clen;
            w += adv;
        }
        line_buf[bpos] = '\0';
        pp_font_draw_utf8(c, role, fsize, 0, 1, PP_GRAY_BLACK, x, cur_y, max_w, line_buf);
        cur_y += line_h;
    }
}

/* ---- 四大核心视图与半屏卡片绘制 / View Renderers ---- */

static int lib_rows_per_page(uint16_t canvas_h) {
    bool landscape = (canvas_h < 800);
    if (landscape) return s_app.has_resume_card ? 3 : 4;
    return s_app.has_resume_card ? 7 : 8;
}

static void render_view_library(pp_canvas_t *c) {
    pp_canvas_clear(c);

    char top_left[PP_MAX_PATH];
    if (s_app.cur_rel_dir[0]) {
        snprintf(top_left, sizeof(top_left), "◀ 返回上级 | /Books/%s", s_app.cur_rel_dir);
    } else {
        snprintf(top_left, sizeof(top_left), "墨简书架 (/Books)");
    }
    draw_topbar(c, top_left, NULL);
    if (!s_app.cur_rel_dir[0]) {
        draw_button(c, (pp_rect_t){ (int16_t)(c->width - 308), 11, 128, 42 }, "阅读记录", false);
    }

    int cur_y = 68;
    // Crash Guard 安全恢复提示横幅
    if (s_app.banner_msg[0]) {
        pp_canvas_fill_rect(c, 20, cur_y, c->width - 40, 44, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                          32, cur_y + 11, c->width - 64, s_app.banner_msg);
        cur_y += 50;
    }

    // 置顶「继续阅读」大卡片（左侧展示 .cov 96×132 中式线装书封）
    if (s_app.has_resume_card) {
        const int card_h = (c->height < 800) ? 144 : 164;
        pp_rect_t card = { 24, (int16_t)(cur_y + 6), (int16_t)(c->width - 48), (int16_t)card_h };
        pp_canvas_fill_rect(c, card.x, card.y, card.w, card.h, PP_GRAY_PAPER_TINT);
        pp_canvas_stroke_rect(c, card.x, card.y, card.w, card.h,
                              s_app.lib_focus_idx == 0 ? 3 : 2, PP_GRAY_BLACK);

        const char *cov_tag = s_app.resume_anchor.format[0] ? s_app.resume_anchor.format : "藏书";
        uint8_t *cov_4bpp = s_app.scratch_cover_4bpp;
        if (pp_store_get_or_build_mini_cover(s_app.resume_anchor.book_crc32,
                                             s_app.resume_anchor.book_title, cov_tag, cov_4bpp)) {
            int cy = card.y + (card.h - PP_COVER_THUMB_H) / 2;
            pp_canvas_blit_4bpp(c, card.x + 16, cy, cov_4bpp, PP_COVER_THUMB_W, PP_COVER_THUMB_H);
        }

        const int tx = card.x + 130;
        const int tw = card.w - 148;
        pp_canvas_fill_rect(c, tx, card.y + 20, 88, 30, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 3, PP_GRAY_WHITE,
                          tx + 8, card.y + 24, 76, "继续阅读");

        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 1, PP_GRAY_BLACK,
                          tx, card.y + 60, tw, s_app.resume_anchor.book_title);

        char sub[160];
        uint32_t rmin = s_app.resume_anchor.total_read_sec / 60U;
        if (rmin > 0) {
            snprintf(sub, sizeof(sub), "%s · 已读 %u%% · %u分钟",
                     s_app.resume_anchor.chapter_name[0] ? s_app.resume_anchor.chapter_name : "正文",
                     (unsigned)s_app.resume_anchor.progress_pct, (unsigned)rmin);
        } else {
            snprintf(sub, sizeof(sub), "%s · 已读 %u%%",
                     s_app.resume_anchor.chapter_name[0] ? s_app.resume_anchor.chapter_name : "正文",
                     (unsigned)s_app.resume_anchor.progress_pct);
        }
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          tx, card.y + card.h - 38, tw - 90, sub);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                          card.x + card.w - 104, card.y + card.h - 42, 92, "继续 ▶");

        cur_y += card_h + 16;
    }

    // 全新空 TF 卡零迷茫双大按钮引导态
    if (s_app.empty_sd_card) {
        pp_rect_t b_wifi = { 48, (int16_t)(cur_y + 12), (int16_t)((c->width - 116) / 2), 82 };
        pp_rect_t b_usb  = { (int16_t)(b_wifi.x + b_wifi.w + 20), b_wifi.y, b_wifi.w, 82 };
        draw_button(c, b_wifi, "手机扫码无线传书", true);
        draw_button(c, b_usb, "开启电脑 U 盘模式", false);
        cur_y += 106;
    }

    const int footer_y = c->height - 76;
    const int avail_h  = footer_y - cur_y;
    int per_page       = lib_rows_per_page(c->height);
    if (avail_h / PP_LIST_ROW_MIN_H < per_page && avail_h >= PP_LIST_ROW_MIN_H) {
        per_page = avail_h / PP_LIST_ROW_MIN_H;
    }
    if (per_page < 1) per_page = 1;
    const int row_h = avail_h / per_page;

    int list_focus = s_app.has_resume_card ? (s_app.lib_focus_idx - 1) : s_app.lib_focus_idx;
    if (list_focus >= 0) s_app.lib_page = list_focus / per_page;
    int total_pages = (s_app.lib_count + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;
    if (s_app.lib_page >= total_pages) s_app.lib_page = total_pages - 1;

    int start_idx = s_app.lib_page * per_page;
    for (int r = 0; r < per_page && (start_idx + r) < s_app.lib_count; ++r) {
        const lib_item_t *it = &s_app.lib_items[start_idx + r];
        int ry = cur_y + r * row_h;
        bool focused = (list_focus == start_idx + r);

        if (focused) {
            pp_canvas_fill_rect(c, 16, ry + 4, c->width - 32, row_h - 8, PP_GRAY_PAPER_TINT);
            pp_canvas_fill_rect(c, 16, ry + 4, 4, row_h - 8, PP_GRAY_BLACK);
        }
        pp_canvas_hline(c, 24, ry + row_h - 1, c->width - 48, PP_GRAY_LIGHT);

        char label[PP_MAX_NAME + 16];
        snprintf(label, sizeof(label), "%s  %s", it->is_dir ? "[目录]" : "·", it->display);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, focused ? 1 : 0, 1,
                          PP_GRAY_BLACK, 32, ry + (row_h - PP_UI_PX_MD) / 2, c->width - 236, label);

        char meta[64];
        const char *fcode = it->fmt_code[0] ? it->fmt_code : "TXT";
        if (it->is_dir) {
            snprintf(meta, sizeof(meta), "%u 本 >", (unsigned)it->sub_count);
        } else if (it->has_progress && it->progress_pct >= 100) {
            snprintf(meta, sizeof(meta), "%s · 已读完", fcode);
        } else if (it->has_progress && it->read_min > 0) {
            snprintf(meta, sizeof(meta), "%s · %u%% · %u分",
                     fcode, (unsigned)it->progress_pct, (unsigned)it->read_min);
        } else if (it->has_progress) {
            snprintf(meta, sizeof(meta), "%s · 已读 %u%%", fcode, (unsigned)it->progress_pct);
        } else {
            snprintf(meta, sizeof(meta), "%s · 未读", fcode);
        }
        int mw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, meta);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          c->width - 32 - mw, ry + (row_h - PP_UI_PX_FOOTER) / 2, mw + 6, meta);
    }

    // 底栏 76px：整页翻页指示 + 右下角设置入口
    pp_canvas_fill_rect(c, 0, footer_y, c->width, 76, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);

    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_BLACK,
                      28, footer_y + 25, 160, "◀ 上一页");

    char pg_str[48];
    snprintf(pg_str, sizeof(pg_str), "第 %d / %d 页", s_app.lib_page + 1, total_pages);
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pg_str);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      (c->width - pw) / 2, footer_y + 27, pw + 8, pg_str);

    const char *set_lbl = "系统设置 ▶";
    int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, set_lbl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                      c->width - 28 - sw, footer_y + 25, sw + 8, set_lbl);
}

static void render_plato_footer(pp_canvas_t *c) {
    if (!s_app.cfg.style.show_footer || !s_app.doc) return;
    const int foot_y = c->height - 52;
    pp_canvas_fill_rect(c, 0, foot_y, c->width, 52, PP_GRAY_WHITE);

    const char *ch_name = pp_book_chapter_title(s_app.doc);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      s_app.cfg.style.margin_h_px, foot_y + 12, c->width / 2, ch_name);

    uint8_t pct = pp_book_progress_pct(s_app.doc);
    char pstr[32];
    snprintf(pstr, sizeof(pstr), "%u%% · ", (unsigned)pct);
    int right_edge = c->width - s_app.cfg.style.margin_h_px;
    draw_status_battery(c, right_edge, foot_y + 12, PP_UI_PX_FOOTER);
    int bat_reserve = (!s_app.pmu.is_charging && s_app.pmu.battery_percent <= 10) ? 74 : 52;
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pstr);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      right_edge - bat_reserve - pw, foot_y + 12, pw + 6, pstr);

    // 底沿 4px Plato 风格章节微刻度进度条 (y = height-5 .. height-1)
    const int bar_y = c->height - 4;
    pp_canvas_hline(c, 0, bar_y + 1, c->width, PP_GRAY_LIGHT);
    int fill_w = ((int)c->width * (int)pct) / 100;
    if (fill_w > 0) {
        pp_canvas_fill_rect(c, 0, bar_y, fill_w, 2, PP_GRAY_BLACK);
        int dot_x = fill_w < c->width - 3 ? fill_w : c->width - 3;
        pp_canvas_fill_rect(c, dot_x - 1, bar_y - 1, 4, 4, PP_GRAY_BLACK);
    }
    int n_ch = pp_book_chapter_count(s_app.doc);
    int step = n_ch > 40 ? (n_ch / 40) : 1;
    for (int i = 1; i < n_ch; i += step) {
        const pp_chapter_entry_t *ce = pp_book_get_chapter(s_app.doc, i);
        if (ce && ce->pct_mark > 0 && ce->pct_mark < 100) {
            int tx = ((int)c->width * (int)ce->pct_mark) / 100;
            pp_canvas_vline(c, tx, c->height - 5, 5, PP_GRAY_DARK);
        }
    }
}

static void render_reader_base_and_overlays(pp_canvas_t *c, bool partial_popover_only) {
    int hl_s = -1, hl_e = -1;
    if (s_app.view == PP_VIEW_DICT_POPOVER && s_app.dict_res.found) {
        const pp_dict_match_t *m = &s_app.dict_res.candidates[s_app.dict_res.active_idx];
        hl_s = m->glyph_start;
        hl_e = m->glyph_end;
    } else if (s_app.view == PP_VIEW_EXCERPT_POPOVER) {
        hl_s = s_app.exc_sel_start;
        hl_e = s_app.exc_sel_end;
    }

    if (!partial_popover_only) {
        pp_canvas_clear(c);
        pp_typeset_render_page_ex(c, &s_app.cur_page, &s_app.cfg, hl_s, hl_e,
                                  s_app.underline_mask, pp_book_fetch_image, s_app.doc);
        render_plato_footer(c);
    }

    // 顶部免打扰摘录保存微提示 Toast
    if (s_app.toast_msg[0]) {
        int tw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, s_app.toast_msg) + 32;
        int tx = (c->width - tw) / 2;
        pp_canvas_fill_rect(c, tx, 10, tw, 36, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                          tx + 16, 18, tw - 24, s_app.toast_msg);
    }

    // 1. 页内注释半屏卡片 (340px)
    if (s_app.view == PP_VIEW_FOOTNOTE_POPOVER) {
        const int ph = c->height < 800 ? 260 : 340;
        const int py = c->height - ph;
        pp_canvas_fill_rect(c, 0, py, c->width, ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, py, c->width, 3, PP_GRAY_BLACK);

        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                          28, py + 18, c->width - 180, "页内注释预览（免跳转）");
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          c->width - 148, py + 20, 128, "轻触关闭 ✕");
        pp_canvas_hline(c, 24, py + 56, c->width - 48, PP_GRAY_LIGHT);

        draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_MD,
                                  28, py + 72, c->width - 56, ph - 92, 42, s_app.active_footnote);
        render_plato_footer(c);
        return;
    }

    // 2. 本地离线词典半屏卡片 (340px，支持一键切换整句摘录)
    if (s_app.view == PP_VIEW_DICT_POPOVER && s_app.dict_res.found) {
        const int ph = c->height < 800 ? 260 : 340;
        const int py = c->height - ph;
        const pp_dict_match_t *cur = &s_app.dict_res.candidates[s_app.dict_res.active_idx];

        pp_canvas_fill_rect(c, 0, py, c->width, ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, py, c->width, 3, PP_GRAY_BLACK);

        char head_line[160];
        snprintf(head_line, sizeof(head_line), "【%s】 %s", cur->headword, cur->phonetic);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 1, PP_GRAY_BLACK,
                          24, py + 18, c->width - 376, head_line);

        const int bw = 80, bh = 44, by = py + 12;
        draw_button(c, (pp_rect_t){ (int16_t)(c->width - 364), (int16_t)by, bw, bh }, "-缩字", false);
        draw_button(c, (pp_rect_t){ (int16_t)(c->width - 276), (int16_t)by, bw, bh }, "+扩词", false);
        draw_button(c, (pp_rect_t){ (int16_t)(c->width - 188), (int16_t)by, 76, bh }, "选句", false);
        draw_button(c, (pp_rect_t){ (int16_t)(c->width - 104), (int16_t)by, 84, bh }, "摘词", true);

        pp_canvas_hline(c, 24, py + 66, c->width - 48, PP_GRAY_LIGHT);
        draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_MD,
                                  28, py + 80, c->width - 56, ph - 136, 40, cur->definition);
        render_plato_footer(c);
        return;
    }

    // 2b. 智能自然句摘录半屏卡片 (PP_VIEW_EXCERPT_POPOVER)
    if (s_app.view == PP_VIEW_EXCERPT_POPOVER) {
        const int ph = c->height < 800 ? 292 : 368;
        const int py = c->height - ph;
        pp_canvas_fill_rect(c, 0, py, c->width, ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, py, c->width, 3, PP_GRAY_BLACK);

        int sel_chars = (s_app.exc_sel_end > s_app.exc_sel_start)
                            ? (s_app.exc_sel_end - s_app.exc_sel_start)
                            : 0;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                          24, py + 14, 240, "智能句子摘录");
        char sel_meta[80];
        snprintf(sel_meta, sizeof(sel_meta), "已选 %d 字 · 轻触正文取消", sel_chars);
        int smw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, sel_meta);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          c->width - 24 - smw, py + 16, smw + 8, sel_meta);

        // 实时预览框
        int box_y = py + 48;
        int box_h = ph - 188;
        pp_canvas_fill_rect(c, 24, box_y, c->width - 48, box_h, PP_GRAY_PAPER_TINT);
        pp_canvas_stroke_rect(c, 24, box_y, c->width - 48, box_h, 1, PP_GRAY_BLACK);

        char quote_buf[512] = { 0 };
        pp_typeset_extract_span_text(&s_app.cur_page, s_app.exc_sel_start, s_app.exc_sel_end,
                                     quote_buf, sizeof(quote_buf));
        draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_BADGE,
                                  36, box_y + 12, c->width - 72, box_h - 20, 34, quote_buf);

        // 第一排：五键自然句边界调整 [◀上句] [◀前扩] [选整段] [后扩▶] [下句▶]
        const char *s_btns[5] = { "◀上句", "◀前扩", "选整段", "后扩▶", "下句▶" };
        int ry1  = py + ph - 128;
        int b5_w = (c->width - 48 - 10 * 4) / 5;
        for (int i = 0; i < 5; ++i) {
            int bx = 24 + i * (b5_w + 10);
            draw_button(c, (pp_rect_t){ (int16_t)bx, (int16_t)ry1, (int16_t)b5_w, 50 }, s_btns[i], false);
        }

        // 第二排：[摘录簿 (N)] + [✓ 保存金句摘录 (KEY2)]
        int ry2 = py + ph - 66;
        int left_w = ((c->width - 60) * 2) / 5;
        int right_w = (c->width - 60) - left_w;
        char nb_lbl[48];
        snprintf(nb_lbl, sizeof(nb_lbl), "摘录簿 (%d)", s_app.excerpt_count);
        draw_button(c, (pp_rect_t){ 24, (int16_t)ry2, (int16_t)left_w, 52 }, nb_lbl, false);
        draw_button(c, (pp_rect_t){ (int16_t)(24 + left_w + 12), (int16_t)ry2, (int16_t)right_w, 52 },
                    "✓ 保存金句摘录 (KEY2)", true);
        return;
    }

    // 3. 阅读快捷控制半屏浮层 (VIEW_READER_MENU)
    if (s_app.view == PP_VIEW_READER_MENU) {
        const bool has_undo = s_app.jump_undo.valid;
        const int  mh = (c->height < 800) ? (has_undo ? 380 : 330) : (has_undo ? 512 : 456);
        const int  my = c->height - mh;

        pp_canvas_fill_rect(c, 0, my, c->width, mh, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, my, c->width, 3, PP_GRAY_BLACK);

        int ry = my + 14;
        if (has_undo) {
            char undo_lbl[96];
            snprintf(undo_lbl, sizeof(undo_lbl), "↩ 撤回跳转前原位置：%s", s_app.jump_undo.label);
            draw_button(c, (pp_rect_t){ 24, (int16_t)ry, (int16_t)(c->width - 48), 52 }, undo_lbl, true);
            ry += 62;
        }

        // Row 1: [◀上章] [-5页]  进度%  [+5页] [下章▶]
        const int r_gap = 12;
        const int b4_w  = (c->width - 48 - 110 - r_gap * 4) / 4;
        const int r1_h  = (c->height < 800) ? 62 : 76;
        draw_button(c, (pp_rect_t){ 24, (int16_t)ry, (int16_t)b4_w, (int16_t)r1_h }, "◀上章", false);
        draw_button(c, (pp_rect_t){ (int16_t)(24 + b4_w + r_gap), (int16_t)ry, (int16_t)b4_w, (int16_t)r1_h }, "-5页", false);

        char pct_lbl[16];
        snprintf(pct_lbl, sizeof(pct_lbl), "%u%%", (unsigned)pp_book_progress_pct(s_app.doc));
        int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, pct_lbl);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 1, PP_GRAY_BLACK,
                          (c->width - pw) / 2, ry + (r1_h - PP_UI_PX_MD) / 2, 100, pct_lbl);

        int rx3 = c->width - 24 - b4_w * 2 - r_gap;
        draw_button(c, (pp_rect_t){ (int16_t)rx3, (int16_t)ry, (int16_t)b4_w, (int16_t)r1_h }, "+5页", false);
        draw_button(c, (pp_rect_t){ (int16_t)(rx3 + b4_w + r_gap), (int16_t)ry, (int16_t)b4_w, (int16_t)r1_h }, "下章▶", false);
        ry += r1_h + 14;

        // Row 2: 字号 [A-] 30px [A+]  + 方向旋转切换
        char sz_str[32];
        snprintf(sz_str, sizeof(sz_str), "字号 %upx", (unsigned)s_app.cfg.style.font_size_px);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_BLACK,
                          28, ry + (r1_h - PP_UI_PX_BADGE) / 2, 130, sz_str);
        draw_button(c, (pp_rect_t){ 162, (int16_t)ry, 88, (int16_t)r1_h }, "A-", false);
        draw_button(c, (pp_rect_t){ 260, (int16_t)ry, 88, (int16_t)r1_h }, "A+", false);

        char ori_btn[48];
        snprintf(ori_btn, sizeof(ori_btn), "%s ⟳", orientation_label(s_app.cfg.orientation));
        draw_button(c, (pp_rect_t){ 362, (int16_t)ry, (int16_t)(c->width - 386), (int16_t)r1_h }, ori_btn, false);
        ry += r1_h + 14;

        // Row 3: 字体与版式精调专页入口
        const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
        char fp_lbl[128];
        snprintf(fp_lbl, sizeof(fp_lbl), "字体：%s (+%u) · 版式精调 ▶",
                 fe->display_name, (unsigned)s_app.cfg.style.weight_level);
        draw_button(c, (pp_rect_t){ 24, (int16_t)ry, (int16_t)(c->width - 48), (int16_t)r1_h }, fp_lbl, true);
        ry += r1_h + 14;

        // Row 4: [目录] [摘录] [全刷] [设置] [书架]
        const char *r4_labels[5] = { "目录", "摘录", "全刷", "设置", "书架" };
        int b5_w = (c->width - 48 - 10 * 4) / 5;
        for (int i = 0; i < 5; ++i) {
            int bx = 24 + i * (b5_w + 10);
            draw_button(c, (pp_rect_t){ (int16_t)bx, (int16_t)ry, (int16_t)b5_w, (int16_t)r1_h },
                        r4_labels[i], false);
        }
        return;
    }

    // 4. 首次上手「单屏线框交互导览蒙版」
    if (s_app.show_onboarding) {
        pp_canvas_fill_rect(c, 24, 32, c->width - 48, c->height - 64, PP_GRAY_WHITE);
        pp_canvas_stroke_rect(c, 24, 32, c->width - 48, c->height - 64, 3, PP_GRAY_BLACK);

        const char *head = "【 墨简 · 一图上手导览 】";
        int hw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, head);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 1, PP_GRAY_BLACK,
                          (c->width - hw) / 2, 54, c->width - 80, head);
        pp_canvas_hline(c, 44, 104, c->width - 88, PP_GRAY_BLACK);

        int z1 = 24 + (c->width - 48) / 4;
        int z2 = 24 + ((c->width - 48) * 3) / 4;
        pp_canvas_dashed_vline(c, z1, 114, c->height - 230, 8, 6, PP_GRAY_DARK);
        pp_canvas_dashed_vline(c, z2, 114, c->height - 230, 8, 6, PP_GRAY_DARK);

        bool mirrored = (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 1, PP_GRAY_BLACK,
                          44, c->height / 2 - 30, z1 - 54, mirrored ? "下一页" : "上一页");
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 1, PP_GRAY_BLACK,
                          z2 + 18, c->height / 2 - 30, c->width - 44 - z2, mirrored ? "上一页" : "下一页");

        const char *tips[] = {
            "• 轻触中区 / 短按 KEY2：呼出菜单",
            "• 长按正文汉字：本地离线词典查词",
            "• 轻触 [注1] / 插图：看注释 / 看大图",
            "★ 任意界面【长按 KEY2】：回书架！",
            "★ 右侧电源键短按：定格当前页休眠",
        };
        int ty = 156;
        for (size_t i = 0; i < sizeof(tips) / sizeof(tips[0]); ++i) {
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, i >= 3 ? 1 : 0, 1,
                              PP_GRAY_BLACK, z1 + 16, ty, z2 - z1 - 32, tips[i]);
            ty += 52;
        }

        draw_button(c, (pp_rect_t){ 64, (int16_t)(c->height - 108), (int16_t)(c->width - 128), 60 },
                    "轻触任意处或按任意键开始阅读", true);
    }
}

static void render_view_font_settings(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, "◀ 应用并返回正文", "恢复默认");

    const pp_reader_style_t *st = &s_app.pending_style;
    const int prev_h = (c->height < 800) ? 140 : 232;
    pp_rect_t pbox = { 24, 76, (int16_t)(c->width - 48), (int16_t)prev_h };
    pp_canvas_fill_rect(c, pbox.x, pbox.y, pbox.w, pbox.h, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, pbox.x, pbox.y, pbox.w, pbox.h, 2, PP_GRAY_BLACK);

    // 在顶部实时预览窗内渲染真实合成加粗与 Gamma 黑度效果（不触发整章重排！）
    // Live preview box reflects synthetic bold, Gamma contrast, size, and line spacing immediately.
    const char *sample_l1 = "    暮色四合，北风卷着碎雨扑打在窗纸上。";
    const char *sample_l2 = "“一日色变，两日香变，三日味变。”李善德轻敲算筹。";
    int lh = ((int)st->font_size_px * (int)st->line_height_x100 + 50) / 100;
    pp_font_draw_utf8(c, PP_FONT_ROLE_BODY, st->font_size_px, st->weight_level, st->contrast_mode,
                      PP_GRAY_BLACK, pbox.x + 18, pbox.y + 18, pbox.w - 36, sample_l1);
    if (pbox.y + 18 + lh + st->font_size_px < pbox.y + pbox.h - 28) {
        pp_font_draw_utf8(c, PP_FONT_ROLE_BODY, st->font_size_px, st->weight_level, st->contrast_mode,
                          PP_GRAY_BLACK, pbox.x + 18, pbox.y + 18 + lh, pbox.w - 36, sample_l2);
    }

    int cpl = (c->width - st->margin_h_px * 2) / (st->font_size_px + st->letter_spacing_px);
    char hint[96];
    snprintf(hint, sizeof(hint), "当前约 %d 字/行 · 局部快刷预览，返回正文时执行一次重排", cpl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      pbox.x + 18, pbox.y + pbox.h - 28, pbox.w - 36, hint);

    // 双页签切换栏
    int tab_y = pbox.y + pbox.h + 12;
    int half_w = (c->width - 48) / 2;
    draw_button(c, (pp_rect_t){ 24, (int16_t)tab_y, (int16_t)half_w, 64 },
                "1. 字体与黑度", s_app.font_panel_tab == 0);
    draw_button(c, (pp_rect_t){ (int16_t)(24 + half_w), (int16_t)tab_y, (int16_t)half_w, 64 },
                "2. 间距与预设", s_app.font_panel_tab == 1);

    const char *wt_names[4] = { "标准 0", "+1 微粗", "+2 中粗", "+3 浓黑" };
    const char *ct_names[4] = { "柔和灰阶", "标准印刷", "浓郁锐利", "纯黑二值(DU)" };
    const char *im_names[3] = { "自动16灰阶", "黑白网点速刷", "仅占位框" };

    char labels[5][48];
    char vals[5][96];
    if (s_app.font_panel_tab == 0) {
        const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
        snprintf(labels[0], 48, "正文字体");
        snprintf(vals[0], 96, "◀ %s (%d/%d) ▶", fe->display_name, s_app.selected_font_idx + 1, pp_font_count());
        snprintf(labels[1], 48, "笔画字重");
        snprintf(vals[1], 96, "%s ⟳", wt_names[st->weight_level & 3]);
        snprintf(labels[2], 48, "灰阶黑度");
        snprintf(vals[2], 96, "%s ⟳", ct_names[st->contrast_mode & 3]);
        snprintf(labels[3], 48, "界面字体");
        snprintf(vals[3], 96, "%s", s_app.cfg.ui_follow_reader_font ? "跟随正文字体" : "固定内置圆体");
        snprintf(labels[4], 48, "页面插图");
        snprintf(vals[4], 96, "%s ⟳", im_names[s_app.cfg.epub_image_mode % 3]);
    } else {
        snprintf(labels[0], 48, "正文字号");
        snprintf(vals[0], 96, "%u px (点按循环 22~44px)", (unsigned)st->font_size_px);
        snprintf(labels[1], 48, "汉字字距");
        snprintf(vals[1], 96, "%+d px ⟳", (int)st->letter_spacing_px);
        snprintf(labels[2], 48, "正文行距");
        snprintf(vals[2], 96, "%u.%02ux ⟳", (unsigned)(st->line_height_x100 / 100), (unsigned)(st->line_height_x100 % 100));
        snprintf(labels[3], 48, "段距与缩进");
        snprintf(vals[3], 96, "段距 0.%uem · 首行%s", (unsigned)(st->para_spacing_x100 / 10),
                 st->first_line_indent_2em ? "2格" : "关闭");
        if (c->width > c->height) {
            snprintf(labels[4], 48, "横屏分栏与底栏");
            snprintf(vals[4], 96, "%s · 底栏%s",
                     s_app.cfg.landscape_two_column ? "双栏书页" : "单栏宽幅",
                     st->show_footer ? "显" : "隐");
        } else {
            snprintf(labels[4], 48, "页边距与底栏");
            snprintf(vals[4], 96, "边距 %upx · 底栏%s", (unsigned)st->margin_h_px, st->show_footer ? "显" : "隐");
        }
    }

    int rows_top = tab_y + 72;
    int preset_y = c->height - 76;
    int row_h    = (preset_y - rows_top) / 5;
    for (int i = 0; i < 5; ++i) {
        int ry = rows_top + i * row_h;
        if (s_app.font_focus_row == i) {
            pp_canvas_fill_rect(c, 20, ry + 2, c->width - 40, row_h - 4, PP_GRAY_PAPER_TINT);
            pp_canvas_fill_rect(c, 20, ry + 2, 4, row_h - 4, PP_GRAY_BLACK);
        }
        pp_canvas_hline(c, 24, ry + row_h - 1, c->width - 48, PP_GRAY_LIGHT);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 1, PP_GRAY_BLACK,
                          32, ry + (row_h - PP_UI_PX_MD) / 2, 220, labels[i]);
        int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, vals[i]);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                          c->width - 32 - vw, ry + (row_h - PP_UI_PX_BADGE) / 2, c->width - 260, vals[i]);
    }

    // 底栏常驻三组快捷预设
    pp_canvas_fill_rect(c, 0, preset_y, c->width, 76, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, preset_y, c->width, PP_GRAY_BLACK);
    int pw = (c->width - 48 - 24) / 3;
    for (int i = 0; i < PP_PRESET_COUNT; ++i) {
        draw_button(c, (pp_rect_t){ (int16_t)(24 + i * (pw + 12)), (int16_t)(preset_y + 10), (int16_t)pw, 56 },
                    s_app.cfg.presets[i].name, s_app.cfg.active_preset == i);
    }
}

static void render_view_toc(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, "◀ 返回正文", "章节目录");

    int n_ch = pp_book_chapter_count(s_app.doc);
    int footer_y = c->height - 72;
    int per_page = (c->height < 800) ? 4 : 8;
    int row_h = (footer_y - 72) / per_page;

    int page = s_app.toc_focus_idx / per_page;
    int total_pages = (n_ch + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;

    int start = page * per_page;
    int cur_ch = pp_book_current_chapter_index(s_app.doc);
    for (int r = 0; r < per_page && (start + r) < n_ch; ++r) {
        int idx = start + r;
        const pp_chapter_entry_t *ce = pp_book_get_chapter(s_app.doc, idx);
        int ry = 72 + r * row_h;
        if (idx == s_app.toc_focus_idx) {
            pp_canvas_fill_rect(c, 20, ry + 4, c->width - 40, row_h - 8, PP_GRAY_PAPER_TINT);
            pp_canvas_fill_rect(c, 20, ry + 4, 4, row_h - 8, PP_GRAY_BLACK);
        }
        pp_canvas_hline(c, 24, ry + row_h - 1, c->width - 48, PP_GRAY_LIGHT);
        char line[PP_MAX_NAME + 8];
        snprintf(line, sizeof(line), "%s%s", idx == cur_ch ? "▶ " : "", ce->title);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, idx == cur_ch ? 1 : 0, 1,
                          PP_GRAY_BLACK, 34, ry + (row_h - PP_UI_PX_MD) / 2, c->width - 140, line);
        char pct[16];
        snprintf(pct, sizeof(pct), "%u%%", (unsigned)ce->pct_mark);
        int mw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pct);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          c->width - 34 - mw, ry + (row_h - PP_UI_PX_FOOTER) / 2, 80, pct);
    }

    pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);
    char info[64];
    snprintf(info, sizeof(info), "第 %d / %d 页（共 %d 章）", page + 1, total_pages, n_ch);
    int iw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, info);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      (c->width - iw) / 2, footer_y + 24, iw + 12, info);
}

static void render_view_reading_stats(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, s_app.stats_return_view == PP_VIEW_READER ? "◀ 返回正文" : "◀ 返回书架",
                "ORD-1 开放阅读数据");

    int tab_y  = 74;
    int half_w = (c->width - 48) / 2;
    draw_button(c, (pp_rect_t){ 24, (int16_t)tab_y, (int16_t)half_w, 56 },
                "1. 阅读记录与热力图", s_app.stats_tab == 0);
    char tab2_lbl[48];
    snprintf(tab2_lbl, sizeof(tab2_lbl), "2. 金句摘录簿 (%d)", s_app.excerpt_count);
    draw_button(c, (pp_rect_t){ (int16_t)(24 + half_w), (int16_t)tab_y, (int16_t)half_w, 56 },
                tab2_lbl, s_app.stats_tab == 1);

    int footer_y = c->height - 76;

    if (s_app.stats_tab == 0) {
        const pp_stats_overview_t *st = &s_app.stats_ov;
        int cur_y = 142;

        // 顶部 4 组核心指标卡片（竖屏 2×2，横屏 1×4）
        char m_titles[4][24] = { "今日阅读", "累计时长", "连续打卡", "藏书与金句" };
        char m_vals[4][64];
        snprintf(m_vals[0], sizeof(m_vals[0]), "%u 分 · %u 页",
                 (unsigned)((st->today_read_sec + 59U) / 60U), (unsigned)st->today_pages);
        snprintf(m_vals[1], sizeof(m_vals[1]), "%u 小时 %u 分",
                 (unsigned)(st->total_read_sec / 3600U), (unsigned)((st->total_read_sec % 3600U) / 60U));
        snprintf(m_vals[2], sizeof(m_vals[2]), "%u 天 (最长 %u 天)",
                 (unsigned)st->current_streak, (unsigned)st->longest_streak);
        snprintf(m_vals[3], sizeof(m_vals[3]), "在读 %u · 读完 %u · %u 句",
                 (unsigned)st->books_reading, (unsigned)st->books_finished, (unsigned)st->total_excerpts);

        if (c->height < 800) {
            int cw4 = (c->width - 48 - 12 * 3) / 4;
            for (int i = 0; i < 4; ++i) {
                int cx = 24 + i * (cw4 + 12);
                pp_canvas_fill_rect(c, cx, cur_y, cw4, 78, PP_GRAY_PAPER_TINT);
                pp_canvas_stroke_rect(c, cx, cur_y, cw4, 78, 1, PP_GRAY_BLACK);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                                  cx + 12, cur_y + 10, cw4 - 20, m_titles[i]);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                                  cx + 12, cur_y + 40, cw4 - 20, m_vals[i]);
            }
            cur_y += 90;
        } else {
            int cw2 = (c->width - 48 - 12) / 2;
            for (int i = 0; i < 4; ++i) {
                int cx = 24 + (i % 2) * (cw2 + 12);
                int cy = cur_y + (i / 2) * 82;
                pp_canvas_fill_rect(c, cx, cy, cw2, 72, PP_GRAY_PAPER_TINT);
                pp_canvas_stroke_rect(c, cx, cy, cw2, 72, 1, PP_GRAY_BLACK);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                                  cx + 14, cy + 10, cw2 - 24, m_titles[i]);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                                  cx + 14, cy + 38, cw2 - 24, m_vals[i]);
            }
            cur_y += 174;
        }

        // 近 26 周（182 天）5 阶灰阶墨水屏阅读热力图
        int hm_h = (c->height < 800) ? 216 : 284;
        pp_store_draw_heatmap_box(c, 24, cur_y, c->width - 48, hm_h, st);
        cur_y += hm_h + 14;

        // 最近在读书籍进度与时长明细
        if (cur_y + 46 < footer_y) {
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 1, PP_GRAY_BLACK,
                              28, cur_y, c->width - 56, "最近阅读书籍记录（遵循 TF 卡 /ReadingData/progress.tsv 开放规范）");
            cur_y += 30;
            int max_rows = (footer_y - cur_y) / 56;
            if (max_rows > (int)st->recent_book_count) max_rows = (int)st->recent_book_count;
            for (int i = 0; i < max_rows; ++i) {
                const pp_book_record_t *br = &st->recent_books[i];
                int ry = cur_y + i * 56;
                pp_canvas_hline(c, 24, ry + 54, c->width - 48, PP_GRAY_LIGHT);
                char bl[PP_MAX_NAME + 24];
                snprintf(bl, sizeof(bl), "[%s] %s", br->format[0] ? br->format : "BOOK", br->title);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_BLACK,
                                  28, ry + 14, c->width - 250, bl);
                char br_meta[64];
                snprintf(br_meta, sizeof(br_meta), "已读 %u%% · %u 分钟",
                         (unsigned)br->progress_pct, (unsigned)((br->total_read_sec + 59U) / 60U));
                int bmw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, br_meta);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                                  c->width - 28 - bmw, ry + 16, bmw + 8, br_meta);
            }
        }

        pp_canvas_fill_rect(c, 0, footer_y, c->width, 76, PP_GRAY_WHITE);
        pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          24, footer_y + 26, c->width - 320, "跨固件规范：/sdcard/ReadingData/");
        bool is_hm_sleep = (s_app.cfg.sleep_screen_style == PP_SLEEP_READING_HEATMAP);
        draw_button(c, (pp_rect_t){ (int16_t)(c->width - 284), (int16_t)(footer_y + 12), 260, 52 },
                    is_hm_sleep ? "✓ 已设为休眠锁屏" : "设为休眠锁屏热力图", is_hm_sleep);
        return;
    }

    // 页签 2：金句摘录簿（支持一键跳回原文位置与删除）
    int per_page = (c->height < 800) ? 2 : 4;
    int total_pages = (s_app.excerpt_count + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;
    if (s_app.excerpt_page >= total_pages) s_app.excerpt_page = total_pages - 1;
    if (s_app.excerpt_page < 0) s_app.excerpt_page = 0;

    if (s_app.excerpt_count <= 0) {
        const char *empty_msg = "暂无金句摘录 · 阅读页点【摘录】或长按正文选句即可收藏";
        int ew = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, empty_msg);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_DARK,
                          (c->width - ew) / 2, c->height / 2 - 20, c->width - 48, empty_msg);
    } else {
        int list_top = 142;
        int card_h   = (footer_y - list_top - 10 * per_page) / per_page;
        int start    = s_app.excerpt_page * per_page;
        for (int r = 0; r < per_page && (start + r) < s_app.excerpt_count; ++r) {
            const pp_excerpt_t *ex = &s_app.excerpt_list[start + r];
            int cy = list_top + r * (card_h + 10);
            pp_canvas_fill_rect(c, 24, cy, c->width - 48, card_h, PP_GRAY_PAPER_TINT);
            pp_canvas_stroke_rect(c, 24, cy, c->width - 48, card_h, 1, PP_GRAY_BLACK);

            char hdr[200];
            snprintf(hdr, sizeof(hdr), "《%s》 · %s (%u%%)",
                     ex->title[0] ? ex->title : "藏书",
                     ex->chapter[0] ? ex->chapter : "正文",
                     (unsigned)ex->progress_pct);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 1, PP_GRAY_DARK,
                              36, cy + 12, c->width - 260, hdr);

            draw_button(c, (pp_rect_t){ (int16_t)(c->width - 216), (int16_t)(cy + 8), 92, 38 }, "跳原文", false);
            draw_button(c, (pp_rect_t){ (int16_t)(c->width - 114), (int16_t)(cy + 8), 78, 38 }, "删除", false);

            draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_BADGE,
                                      36, cy + 54, c->width - 72, card_h - 62, 34, ex->text);
        }
    }

    pp_canvas_fill_rect(c, 0, footer_y, c->width, 76, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_BLACK,
                      28, footer_y + 25, 160, "◀ 上一页");
    char pg_lbl[64];
    snprintf(pg_lbl, sizeof(pg_lbl), "第 %d / %d 页（共 %d 条）",
             s_app.excerpt_page + 1, total_pages, s_app.excerpt_count);
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pg_lbl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      (c->width - pw) / 2, footer_y + 27, pw + 8, pg_lbl);
    const char *nxt_lbl = "下一页 ▶";
    int nw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, nxt_lbl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_BLACK,
                      c->width - 28 - nw, footer_y + 25, nw + 8, nxt_lbl);
}

static void render_view_settings(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, s_app.settings_return_view == PP_VIEW_READER ? "◀ 返回正文" : "◀ 返回书架",
                "单页极简设置");

    const char *cjk_names[3] = { "禁则+标点挤压+断行重接", "仅避头尾禁则", "原样输出" };
    const char *sleep_names[PP_SLEEP_STYLE_COUNT] = {
        "定格当前阅读页", "极简线装书封", "诗词节气", "自定义透明PNG", "26周阅读热力图"
    };

    char r2[40], r4[40], r6[64];
    if (s_app.cfg.gc16_every_n_pages == 0) snprintf(r2, sizeof(r2), "仅换章全刷");
    else snprintf(r2, sizeof(r2), "每 %u 页", (unsigned)s_app.cfg.gc16_every_n_pages);

    if (s_app.cfg.sleep_timeout_min == 0) snprintf(r4, sizeof(r4), "关闭");
    else snprintf(r4, sizeof(r4), "%u 分钟", (unsigned)s_app.cfg.sleep_timeout_min);

    int v_abs = s_app.vcom_mv < 0 ? -s_app.vcom_mv : (s_app.vcom_mv > 0 ? s_app.vcom_mv : 1620);
    snprintf(r6, sizeof(r6), "[操作导览] · [离线升级] · -%d.%02dV", v_abs / 1000, (v_abs % 1000) / 10);

    const char *titles[6] = {
        "1. 文件传输与管理",
        "2. 全刷清残影频率",
        "3. 中文排版增强",
        "4. 自动休眠时长",
        "5. 休眠锁屏画面",
        "6. 引导重看与固件维护",
    };
    const char *vals[6] = {
        "[ 手机扫码传书 ] · [ USB U盘 ]",
        r2,
        cjk_names[s_app.cfg.cjk_enhance_mode % 3],
        r4,
        sleep_names[s_app.cfg.sleep_screen_style % PP_SLEEP_STYLE_COUNT],
        r6,
    };

    int footer_y = c->height - 64;
    int row_h = (footer_y - 72) / 6;
    for (int i = 0; i < 6; ++i) {
        int ry = 72 + i * row_h;
        if (s_app.setting_focus_idx == i) {
            pp_canvas_fill_rect(c, 20, ry + 3, c->width - 40, row_h - 6, PP_GRAY_PAPER_TINT);
            pp_canvas_fill_rect(c, 20, ry + 3, 4, row_h - 6, PP_GRAY_BLACK);
        }
        pp_canvas_hline(c, 24, ry + row_h - 1, c->width - 48, PP_GRAY_LIGHT);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 1, PP_GRAY_BLACK,
                          32, ry + (row_h - PP_UI_PX_MD) / 2, 260, titles[i]);
        int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, vals[i]);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                          c->width - 32 - vw, ry + (row_h - PP_UI_PX_BADGE) / 2, c->width - 290, vals[i]);
    }

    pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      28, footer_y + 20, c->width - 56,
                      "小纸 Pico · " PP_FW_NAME_FULL " " PP_FW_VERSION " ｜ 射频：物理已关断 (0mA)");
}

static void render_view_wifi_transfer(pp_canvas_t *c) {
    pp_canvas_clear(c);
    char rem[48];
    snprintf(rem, sizeof(rem), "无传输 %02u:%02u 自关",
             (unsigned)(s_app.wifi_remain_sec / 60U), (unsigned)(s_app.wifi_remain_sec % 60U));
    draw_topbar(c, "◀ 结束并关闭 Wi-Fi", rem);

    const char *sub = "手机协同 · 扫码无线传书 / 传字体 / 管目录 / 导摘录";
    int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, sub);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 1, PP_GRAY_BLACK,
                      (c->width - sw) / 2, 92, c->width - 48, sub);

    int qr_size = (c->height < 800) ? 210 : 256;
    int qr_y    = (c->height < 800) ? 140 : 170;

    if (s_app.wifi_is_sta) {
        pp_qrcode_t qr_url;
        if (pp_qrcode_encode_text(s_app.wifi_url, &qr_url)) {
            int qx = (c->width - qr_size) / 2;
            pp_canvas_draw_qrcode(c, qx, qr_y, qr_size, &qr_url, true);
            int uw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, s_app.wifi_url);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                              (c->width - uw) / 2, qr_y + qr_size + 14, c->width - 48, s_app.wifi_url);
        }
    } else {
        char wifi_payload[128];
        if (s_app.wifi_pwd[0]) {
            snprintf(wifi_payload, sizeof(wifi_payload), "WIFI:T:WPA;S:%s;P:%s;;",
                     s_app.wifi_ssid, s_app.wifi_pwd);
        } else {
            snprintf(wifi_payload, sizeof(wifi_payload), "WIFI:T:nopass;S:%s;;", s_app.wifi_ssid);
        }
        pp_qrcode_t qr1, qr2;
        int gap = 44;
        int x1 = (c->width - qr_size * 2 - gap) / 2;
        int x2 = x1 + qr_size + gap;
        if (pp_qrcode_encode_text(wifi_payload, &qr1)) {
            pp_canvas_draw_qrcode(c, x1, qr_y, qr_size, &qr1, true);
        }
        if (pp_qrcode_encode_text(s_app.wifi_url, &qr2)) {
            pp_canvas_draw_qrcode(c, x2, qr_y, qr_size, &qr2, true);
        }
        char l1[96], l2[96];
        snprintf(l1, sizeof(l1), "① 扫此连热点 %s", s_app.wifi_ssid);
        snprintf(l2, sizeof(l2), "② 扫此打开 %s", s_app.wifi_url);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 1, PP_GRAY_BLACK,
                          x1, qr_y + qr_size + 12, qr_size + 16, l1);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 1, PP_GRAY_BLACK,
                          x2, qr_y + qr_size + 12, qr_size + 16, l2);
    }

    int card_y = qr_y + qr_size + 62;
    pp_canvas_fill_rect(c, 32, card_y, c->width - 64, 108, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, 32, card_y, c->width - 64, 108, 1, PP_GRAY_BLACK);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_BLACK,
                      48, card_y + 18, c->width - 96, s_app.wifi_status_line);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                      48, card_y + 60, c->width - 96,
                      "手机网页支持上传书籍/字体/词典、整理目录、下载摘录及保存家庭 Wi-Fi");

    draw_button(c, (pp_rect_t){ 64, (int16_t)(c->height - 104), (int16_t)(c->width - 128), 72 },
                "结束无线传书并切断射频 (KEY2)", true);
}

static void render_view_usb_msc(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, "USB U 盘传书模式", NULL);

    int cy = c->height / 2 - 110;
    const char *h1 = "电脑端已挂载 MicroSD 卡盘符";
    int w1 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, h1);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 1, PP_GRAY_BLACK,
                      (c->width - w1) / 2, cy, c->width - 64, h1);

    const char *h2 = "请将电子书 (.epub/.txt/.mobi/.md/.fb2/.cbz) 拖入 Books 目录";
    int w2 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, h2);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_DARK,
                      (c->width - w2) / 2, cy + 58, c->width - 64, h2);

    draw_button(c, (pp_rect_t){ 84, (int16_t)(cy + 140), (int16_t)(c->width - 168), 76 },
                "安全弹出并重扫本地书库 (KEY2)", true);
}

static void render_view_lightbox(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, "◀ 返回原图文页", s_app.lightbox_zoom_2x ? "2x 放大细节 (KEY1/3切换)" : "1x 全宽细看 (KEY1/3放大)");

    uint16_t box_w = (uint16_t)(c->width - 32);
    uint16_t box_h = (uint16_t)(c->height - 132);
    uint16_t req_w = s_app.lightbox_zoom_2x ? (uint16_t)(box_w * 2) : box_w;
    uint16_t req_h = s_app.lightbox_zoom_2x ? (uint16_t)(box_h * 2) : box_h;

    pp_decoded_image_t dec;
    if (pp_book_fetch_image(s_app.doc, s_app.lightbox_zip_idx, req_w, req_h, false, &dec) &&
        dec.pixels_4bpp) {
        int draw_w = dec.width < box_w ? dec.width : box_w;
        int draw_h = dec.height < box_h ? dec.height : box_h;
        int src_x0 = (dec.width - draw_w) / 2;
        int src_y0 = (dec.height - draw_h) / 2;
        int dst_x0 = 16 + (box_w - draw_w) / 2;
        int dst_y0 = 72 + (box_h - draw_h) / 2;

        for (int y = 0; y < draw_h; ++y) {
            const uint8_t *srow = &dec.pixels_4bpp[(size_t)(src_y0 + y) * dec.stride];
            for (int x = 0; x < draw_w; ++x) {
                int sx = src_x0 + x;
                uint8_t b = srow[sx >> 1];
                uint8_t g4 = (sx & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
                pp_canvas_set_pixel(c, dst_x0 + x, dst_y0 + y, g4);
            }
        }
        hal_display_mark_dirty(0, 0, c->width, c->height);
    }

    if (s_app.lightbox_caption[0]) {
        int cw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, s_app.lightbox_caption);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 1, PP_GRAY_DARK,
                          (c->width - cw) / 2, c->height - 44, c->width - 48, s_app.lightbox_caption);
    }
}

static void render_view_low_battery_cutoff(pp_canvas_t *c) {
    pp_canvas_clear(c);
    int bx = 48, by = c->height / 2 - 150, bw = c->width - 96, bh = 300;
    pp_canvas_fill_rect(c, bx, by, bw, bh, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, bx, by, bw, bh, 3, PP_GRAY_BLACK);

    const char *t1 = "🪫 电量已耗尽（<= 3% 安全关机保护）";
    int w1 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, t1);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 1, PP_GRAY_BLACK,
                      (c->width - w1) / 2, by + 56, bw - 32, t1);

    const char *t2 = "当前阅读进度已双备份安全落盘至 TF 卡与芯片 LittleFS";
    int w2 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, t2);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_BLACK,
                      (c->width - w2) / 2, by + 136, bw - 32, t2);

    const char *t3 = "请连接 Type-C 数据线充电后按右侧电源键开机";
    int w3 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, t3);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 1, PP_GRAY_DARK,
                      (c->width - w3) / 2, by + 196, bw - 32, t3);
}

static epd_refresh_mode_t render_view_sleep(pp_canvas_t *c) {
    uint8_t style = s_app.cfg.sleep_screen_style % PP_SLEEP_STYLE_COUNT;

    // 风格 4：26 周阅读热力图与打卡记录全屏锁屏
    if (style == PP_SLEEP_READING_HEATMAP) {
        refresh_pmu_snapshot();
        (void)pp_store_load_stats_overview(&s_app.pmu, &s_app.stats_ov);
        const char *active_t = s_app.doc ? pp_book_title(s_app.doc)
                                         : (s_app.has_resume_card ? s_app.resume_anchor.book_title : NULL);
        pp_store_draw_fullscreen_heatmap(c, &s_app.stats_ov, active_t);
        return EPD_REFRESH_FULL_GC16;
    }

    // 风格 0 / 3：定格当前页面（零闪烁仅刷右下角微型 [休眠] 徽标，可选叠加透明 PNG）
    if (style == PP_SLEEP_RETAIN_PAGE || style == PP_SLEEP_CUSTOM_PNG) {
        if (style == PP_SLEEP_CUSTOM_PNG && hal_storage_is_mounted()) {
            char png_p[PP_MAX_PATH];
            snprintf(png_p, sizeof(png_p), "%s/Lockscreen/overlay.png", hal_sdcard_root());
            (void)pp_image_overlay_png_file(c, png_p);
        }
        const char *badge = "已休眠 · 短按右侧电源键唤醒";
        int bw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, badge) + 24;
        int bx = c->width - bw - 16;
        int by = c->height - 46;
        pp_canvas_fill_rect(c, bx, by, bw, 32, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                          bx + 12, by + 6, bw - 16, badge);
        return (style == PP_SLEEP_CUSTOM_PNG) ? EPD_REFRESH_FULL_GC16 : EPD_REFRESH_FAST_DU;
    }

    if (style == PP_SLEEP_BOOK_COVER) {
        const char *t = s_app.doc ? pp_book_title(s_app.doc) : "墨简静读";
        const char *b = s_app.doc ? pp_book_badge(s_app.doc) : "PicoPure";
        uint8_t pct   = s_app.doc ? pp_book_progress_pct(s_app.doc) : 0;
        uint32_t crc  = s_app.doc ? s_app.resume_anchor.book_crc32 : 1U;
        pp_store_draw_fullscreen_cover(c, crc, t, b, pct);
        return EPD_REFRESH_FULL_GC16;
    }

    // 风格 2：诗词节气静读页
    pp_canvas_clear(c);
    const char *poem = "空山不见人，但闻人语响。";
    const char *sub  = "— 王维《鹿柴》 · 墨简静读 —";
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_BODY, 38, poem);
    pp_font_draw_utf8(c, PP_FONT_ROLE_BODY, 38, 1, 1, PP_GRAY_BLACK,
                      (c->width - pw) / 2, c->height / 2 - 48, c->width - 64, poem);
    int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, sub);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 1, PP_GRAY_DARK,
                      (c->width - sw) / 2, c->height / 2 + 24, c->width - 64, sub);
    return EPD_REFRESH_FULL_GC16;
}

/* ---- 合并帧重绘提交统一出口 / Coalesced Paint Commit Dispatcher ---- */

static void paint_current_view(epd_refresh_mode_t mode, bool partial_popover_only) {
    pp_canvas_t c;
    if (!pp_canvas_begin(&c)) return;

    switch (s_app.view) {
        case PP_VIEW_LIBRARY:
            render_view_library(&c);
            break;
        case PP_VIEW_READER:
        case PP_VIEW_READER_MENU:
        case PP_VIEW_FOOTNOTE_POPOVER:
        case PP_VIEW_DICT_POPOVER:
        case PP_VIEW_EXCERPT_POPOVER:
            render_reader_base_and_overlays(&c, partial_popover_only);
            break;
        case PP_VIEW_READING_STATS:
            render_view_reading_stats(&c);
            break;
        case PP_VIEW_FONT_SETTINGS:
            render_view_font_settings(&c);
            break;
        case PP_VIEW_TOC:
            render_view_toc(&c);
            break;
        case PP_VIEW_SETTINGS:
            render_view_settings(&c);
            break;
        case PP_VIEW_WIFI_TRANSFER:
            render_view_wifi_transfer(&c);
            break;
        case PP_VIEW_USB_MSC:
            render_view_usb_msc(&c);
            break;
        case PP_VIEW_IMAGE_LIGHTBOX:
            render_view_lightbox(&c);
            break;
        case PP_VIEW_LOW_BATTERY_CUTOFF:
            render_view_low_battery_cutoff(&c);
            break;
        case PP_VIEW_SLEEP:
            mode = render_view_sleep(&c);
            break;
    }

    if (mode == EPD_REFRESH_FULL_GC16) {
        s_app.flips_since_gc16 = 0;
    }
    pp_canvas_commit(mode);
}

static epd_refresh_mode_t decide_reader_flip_mode(void) {
    // 翻入含灰阶插图页时，第四阶段自动升级为 MODE_GC16 细腻刷新！
    // Stage 4: Automatically promote to full GC16 when flipping onto a grayscale figure page!
    if (s_app.cur_page.has_grayscale_img) {
        return EPD_REFRESH_FULL_GC16;
    }
    s_app.flips_since_gc16++;
    if (s_app.cfg.gc16_every_n_pages > 0 &&
        s_app.flips_since_gc16 >= s_app.cfg.gc16_every_n_pages) {
        return EPD_REFRESH_FULL_GC16;
    }
    return EPD_REFRESH_FAST_DU;
}

static void enter_sleep_flow(void) {
    save_active_book_progress();
    (void)pp_store_save_config(&s_app.cfg);

    if (s_app.view == PP_VIEW_WIFI_TRANSFER) {
        hal_wifi_portal_stop();
        s_app.view = PP_VIEW_LIBRARY;
    } else if (s_app.view == PP_VIEW_USB_MSC) {
        hal_usb_msc_stop();
        s_app.view = PP_VIEW_LIBRARY;
    } else if (s_app.view == PP_VIEW_READER_MENU ||
               s_app.view == PP_VIEW_FOOTNOTE_POPOVER ||
               s_app.view == PP_VIEW_DICT_POPOVER ||
               s_app.view == PP_VIEW_EXCERPT_POPOVER) {
        s_app.view = PP_VIEW_READER;
        paint_current_view(EPD_REFRESH_FAST_DU, false);
    }

    s_app.prev_view_before_sleep = s_app.view;
    s_app.view = PP_VIEW_SLEEP;
    paint_current_view(EPD_REFRESH_FAST_DU, false);

    // 真机上进入深睡/软睡（CST836U 置入休眠禁触控防包内误触，仅右侧电源键唤醒）。
    // Enter pocket-safe Deep/Soft Sleep on hardware; returns upon Power-key wake (or immediately in simulator).
    hal_pmu_enter_deep_sleep();
}

static void trigger_critical_low_battery_cutoff(void) {
    save_active_book_progress();
    (void)pp_store_save_config(&s_app.cfg);
    s_app.view = PP_VIEW_LOW_BATTERY_CUTOFF;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
    hal_pmu_power_off();
}

static void start_wifi_transfer_view(void) {
    if (hal_wifi_portal_start(s_app.wifi_ssid, sizeof(s_app.wifi_ssid),
                              s_app.wifi_pwd, sizeof(s_app.wifi_pwd),
                              s_app.wifi_url, sizeof(s_app.wifi_url),
                              &s_app.wifi_is_sta)) {
        s_app.wifi_remain_sec = 300;
        snprintf(s_app.wifi_status_line, sizeof(s_app.wifi_status_line),
                 "等待手机扫码连接...（5 分钟无传输自动断电关闭射频）");
        s_app.view = PP_VIEW_WIFI_TRANSFER;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    }
}

static void stop_wifi_transfer_view(void) {
    hal_wifi_portal_stop();
    if (hal_storage_is_mounted()) {
        char fonts_dir[PP_MAX_PATH], dicts_dir[PP_MAX_PATH];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts", hal_sdcard_root());
        pp_font_scan_directory(fonts_dir);
        pp_dict_reload_external(dicts_dir);
    }
    scan_library_dir();
    s_app.view = PP_VIEW_LIBRARY;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void start_usb_msc_view(void) {
    save_active_book_progress();
    if (s_app.doc) {
        pp_book_close(s_app.doc);
        s_app.doc = NULL;
    }
    pp_font_reset_to_builtin();
    if (hal_usb_msc_start()) {
        s_app.view = PP_VIEW_USB_MSC;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    } else {
        scan_library_dir();
        s_app.view = PP_VIEW_LIBRARY;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    }
}

static void stop_usb_msc_view(void) {
    hal_usb_msc_stop();
    if (hal_storage_is_mounted()) {
        char fonts_dir[PP_MAX_PATH], dicts_dir[PP_MAX_PATH];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts", hal_sdcard_root());
        pp_font_scan_directory(fonts_dir);
        pp_font_select_body(fonts_dir, s_app.cfg.style.font_file, s_app.cfg.style.face_index);
        pp_dict_reload_external(dicts_dir);
    }
    scan_library_dir();
    s_app.view = PP_VIEW_LIBRARY;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

/* ---- 字体面板与设置项交互动作逻辑 / Font Panel & Settings Mutators ---- */

static void apply_font_panel_and_return(void) {
    s_app.cfg.style = s_app.pending_style;
    const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
    strncpy(s_app.cfg.style.font_file, fe->file_name, sizeof(s_app.cfg.style.font_file) - 1);
    s_app.cfg.style.face_index = fe->face_index;

    if (hal_storage_is_mounted()) {
        char fonts_dir[PP_MAX_PATH];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        pp_font_select_body(fonts_dir, s_app.cfg.style.font_file, s_app.cfg.style.face_index);
    } else {
        pp_font_reset_to_builtin();
    }
    pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);
    (void)pp_store_save_config(&s_app.cfg);

    if (s_app.doc) {
        (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                     &s_app.cfg, &s_app.cur_page);
        sync_page_excerpt_underlines();
    }
    s_app.view = PP_VIEW_READER;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void cycle_font_panel_row(int row) {
    s_app.cfg.active_preset = -1;
    if (s_app.font_panel_tab == 0) {
        if (row == 0) {
            s_app.selected_font_idx = (s_app.selected_font_idx + 1) % pp_font_count();
            const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
            char fonts_dir[PP_MAX_PATH] = { 0 };
            if (hal_storage_is_mounted()) snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
            pp_font_select_body(fonts_dir, fe->file_name, fe->face_index);
        } else if (row == 1) {
            s_app.pending_style.weight_level = (uint8_t)((s_app.pending_style.weight_level + 1U) & 3U);
            pp_font_clear_glyph_cache();
        } else if (row == 2) {
            s_app.pending_style.contrast_mode = (uint8_t)((s_app.pending_style.contrast_mode + 1U) & 3U);
            pp_font_clear_glyph_cache();
        } else if (row == 3) {
            s_app.cfg.ui_follow_reader_font = !s_app.cfg.ui_follow_reader_font;
            pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);
        } else if (row == 4) {
            s_app.cfg.epub_image_mode = (uint8_t)((s_app.cfg.epub_image_mode + 1U) % 3U);
        }
    } else {
        if (row == 0) {
            uint8_t sz = s_app.pending_style.font_size_px + 2;
            if (sz > 44) sz = 22;
            s_app.pending_style.font_size_px = sz;
        } else if (row == 1) {
            static const int8_t ls_vals[] = { -1, 0, 1, 2, 4 };
            int idx = 0;
            for (int i = 0; i < 5; ++i) if (ls_vals[i] == s_app.pending_style.letter_spacing_px) idx = (i + 1) % 5;
            s_app.pending_style.letter_spacing_px = ls_vals[idx];
        } else if (row == 2) {
            static const uint16_t lh_vals[] = { 135, 155, 170, 190, 210 };
            int idx = 0;
            for (int i = 0; i < 5; ++i) if (lh_vals[i] == s_app.pending_style.line_height_x100) idx = (i + 1) % 5;
            s_app.pending_style.line_height_x100 = lh_vals[idx];
        } else if (row == 3) {
            if (s_app.pending_style.para_spacing_x100 >= 120) {
                s_app.pending_style.para_spacing_x100 = 0;
                s_app.pending_style.first_line_indent_2em = !s_app.pending_style.first_line_indent_2em;
            } else {
                s_app.pending_style.para_spacing_x100 += 40;
            }
        } else if (row == 4) {
            if (hal_display_width() > hal_display_height()) {
                s_app.cfg.landscape_two_column = !s_app.cfg.landscape_two_column;
            } else {
                if (s_app.pending_style.margin_h_px == 24) s_app.pending_style.margin_h_px = 44;
                else if (s_app.pending_style.margin_h_px == 44) s_app.pending_style.margin_h_px = 64;
                else {
                    s_app.pending_style.margin_h_px = 24;
                    s_app.pending_style.show_footer = !s_app.pending_style.show_footer;
                }
            }
        }
    }
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void apply_preset_slot(int pidx) {
    if (pidx < 0 || pidx >= PP_PRESET_COUNT) return;
    const pp_style_preset_t *p = &s_app.cfg.presets[pidx];
    s_app.cfg.active_preset               = (int8_t)pidx;
    s_app.pending_style.font_size_px      = p->font_size_px;
    s_app.pending_style.weight_level      = p->weight_level;
    s_app.pending_style.contrast_mode     = p->contrast_mode;
    s_app.pending_style.letter_spacing_px = p->letter_spacing_px;
    s_app.pending_style.line_height_x100  = p->line_height_x100;
    s_app.pending_style.para_spacing_x100 = p->para_spacing_x100;
    s_app.pending_style.margin_h_px       = p->margin_h_px;
    pp_font_clear_glyph_cache();
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void cycle_setting_row(int row, int touch_x) {
    const int w = hal_display_width();
    if (row == 0) {
        if (touch_x > w * 2 / 3) start_usb_msc_view();
        else start_wifi_transfer_view();
        return;
    }
    if (row == 1) {
        static const uint8_t freqs[] = { 5, 10, 20, 0 };
        int idx = 0;
        for (int i = 0; i < 4; ++i) if (freqs[i] == s_app.cfg.gc16_every_n_pages) idx = (i + 1) % 4;
        s_app.cfg.gc16_every_n_pages = freqs[idx];
    } else if (row == 2) {
        s_app.cfg.cjk_enhance_mode = (uint8_t)((s_app.cfg.cjk_enhance_mode + 1U) % 3U);
    } else if (row == 3) {
        static const uint8_t mins[] = { 5, 15, 30, 0 };
        int idx = 0;
        for (int i = 0; i < 4; ++i) if (mins[i] == s_app.cfg.sleep_timeout_min) idx = (i + 1) % 4;
        s_app.cfg.sleep_timeout_min = mins[idx];
    } else if (row == 4) {
        s_app.cfg.sleep_screen_style = (uint8_t)((s_app.cfg.sleep_screen_style + 1U) % PP_SLEEP_STYLE_COUNT);
    } else if (row == 5) {
        if (touch_x > w / 2 && hal_storage_is_mounted()) {
            char up_path[PP_MAX_PATH], err[96] = { 0 };
            snprintf(up_path, sizeof(up_path), "%s/update.bin", hal_sdcard_root());
            FILE *fu = fopen(up_path, "rb");
            if (!fu) {
                snprintf(up_path, sizeof(up_path), "%s/pico-os-app.bin", hal_sdcard_root());
                fu = fopen(up_path, "rb");
            }
            if (fu) {
                fclose(fu);
                (void)hal_ota_apply_local_file(up_path, err, sizeof(err));
                snprintf(s_app.banner_msg, sizeof(s_app.banner_msg), "离线升级失败：%s", err[0] ? err : "校验错误");
                s_app.view = PP_VIEW_LIBRARY;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
        }
        // 重看首启单屏操作导览
        if (!s_app.doc && s_app.lib_count > 0) {
            (void)open_book_at_path(s_app.lib_items[s_app.lib_count - 1].full_path, true);
        }
        if (s_app.doc) {
            s_app.show_onboarding = true;
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
    }
    (void)pp_store_save_config(&s_app.cfg);
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void cycle_orientation_and_relayout(void) {
    s_app.cfg.orientation = (epd_orientation_t)(((int)s_app.cfg.orientation + 1) & 3);
    hal_display_set_orientation(s_app.cfg.orientation);
    (void)pp_store_save_config(&s_app.cfg);
    if (s_app.doc) {
        (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                     &s_app.cfg, &s_app.cur_page);
        sync_page_excerpt_underlines();
    }
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void open_reading_stats_view(pp_view_t return_view, uint8_t initial_tab) {
    flush_reading_stats(false);
    refresh_pmu_snapshot();
    (void)pp_store_load_stats_overview(&s_app.pmu, &s_app.stats_ov);
    s_app.excerpt_count     = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
    s_app.excerpt_page      = 0;
    s_app.stats_tab         = initial_tab;
    s_app.stats_return_view = return_view;
    s_app.view              = PP_VIEW_READING_STATS;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void open_excerpt_popover_at_glyph(int seed_glyph) {
    if (!s_app.doc || s_app.cur_page.glyph_count == 0) return;
    flush_reading_stats(false);
    pp_reading_anchor_t cur_anc;
    pp_book_fill_anchor(s_app.doc, &cur_anc);
    s_app.excerpt_count = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
    (void)cur_anc;

    if (seed_glyph < 0 || seed_glyph >= (int)s_app.cur_page.glyph_count) seed_glyph = 0;
    if (!pp_typeset_select_sentence(&s_app.cur_page, seed_glyph,
                                    &s_app.exc_sel_start, &s_app.exc_sel_end)) {
        s_app.exc_sel_start = 0;
        s_app.exc_sel_end   = (int)s_app.cur_page.glyph_count;
    }
    s_app.view = PP_VIEW_EXCERPT_POPOVER;
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void save_selected_sentence_excerpt(void) {
    if (!s_app.doc) return;
    char quote[512] = { 0 };
    if (pp_typeset_extract_span_text(&s_app.cur_page, s_app.exc_sel_start, s_app.exc_sel_end,
                                     quote, sizeof(quote)) > 0) {
        refresh_pmu_snapshot();
        pp_reading_anchor_t anc;
        pp_book_fill_anchor(s_app.doc, &anc);

        pp_excerpt_t ex;
        memset(&ex, 0, sizeof(ex));
        ex.book_crc32   = anc.book_crc32;
        strncpy(ex.title, pp_book_title(s_app.doc), sizeof(ex.title) - 1);
        strncpy(ex.chapter, pp_book_chapter_title(s_app.doc), sizeof(ex.chapter) - 1);
        ex.progress_pct = pp_book_progress_pct(s_app.doc);
        ex.spine_index  = anc.spine_index;
        ex.block_index  = s_app.cur_page.start_block_idx;
        ex.offset       = (s_app.exc_sel_start >= 0 && s_app.exc_sel_start < (int)s_app.cur_page.glyph_count)
                              ? s_app.cur_page.glyphs[s_app.exc_sel_start].byte_offset
                              : anc.byte_offset;
        ex.char_len     = (uint16_t)(s_app.exc_sel_end > s_app.exc_sel_start
                                         ? (s_app.exc_sel_end - s_app.exc_sel_start)
                                         : 0);
        strncpy(ex.text, quote, sizeof(ex.text) - 1);

        (void)pp_store_save_excerpt(&ex, &s_app.pmu);
        sync_page_excerpt_underlines();
        int total_all = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
        snprintf(s_app.toast_msg, sizeof(s_app.toast_msg), "✓ 已摘录金句（共 %d 条）", total_all);
        s_app.toast_expire_ms = hal_uptime_ms() + 1800ULL;
    }
    s_app.view = PP_VIEW_READER;
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void jump_to_saved_excerpt(const pp_excerpt_t *ex) {
    if (!ex) return;
    bool same_book = false;
    if (s_app.doc) {
        pp_reading_anchor_t cur;
        pp_book_fill_anchor(s_app.doc, &cur);
        same_book = (cur.book_crc32 == ex->book_crc32);
    }
    if (!same_book) {
        pp_reading_anchor_t saved;
        if (!pp_store_load_progress(ex->book_crc32, &saved) || !saved.book_path[0]) return;
        if (!open_book_at_path(saved.book_path, false)) return;
    }
    if (s_app.doc) {
        (void)pp_book_jump_to_anchor(s_app.doc, ex->spine_index, ex->block_index, ex->offset,
                                     hal_display_width(), hal_display_height(),
                                     &s_app.cfg, &s_app.jump_undo, &s_app.cur_page);
        sync_page_excerpt_underlines();
        save_active_book_progress();
        s_app.view = PP_VIEW_READER;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    }
}

/* ---- 统一输入事件状态机分发 / Unified Event State Machine ---- */

static void handle_key_event(uint8_t key_id, bool is_long) {
    if (key_id == HAL_KEY_POWER) {
        if (s_app.view == PP_VIEW_SLEEP) {
            s_app.view = s_app.prev_view_before_sleep;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
        } else if (is_long) {
            save_active_book_progress();
            hal_pmu_power_off();
        } else {
            enter_sleep_flow();
        }
        return;
    }

    if (s_app.view == PP_VIEW_SLEEP || s_app.view == PP_VIEW_LOW_BATTERY_CUTOFF) {
        return; // 深睡锁屏严禁电容键误触唤醒！ / Ignore capacitive keys during sleep!
    }

    if (s_app.show_onboarding) {
        s_app.show_onboarding   = false;
        s_app.cfg.first_boot_done = true;
        (void)pp_store_save_config(&s_app.cfg);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }

    // 全局逃生红线：除书架自身外（书架长按 KEY2 进设置），任意视图长按 KEY2 一键回书架！
    // Global Escape Rule: Holding KEY2 from any non-Library view returns straight to Bookshelf!
    if (key_id == HAL_KEY_2 && is_long && s_app.view != PP_VIEW_LIBRARY) {
        if (s_app.view == PP_VIEW_FONT_SETTINGS) {
            apply_font_panel_and_return();
        }
        if (s_app.view == PP_VIEW_WIFI_TRANSFER) { stop_wifi_transfer_view(); return; }
        if (s_app.view == PP_VIEW_USB_MSC)       { stop_usb_msc_view(); return; }
        save_active_book_progress();
        scan_library_dir();
        s_app.view = PP_VIEW_LIBRARY;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
        return;
    }

    switch (s_app.view) {
        case PP_VIEW_READER: {
            if (key_id == HAL_KEY_2) {
                s_app.view = PP_VIEW_READER_MENU;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
                return;
            }
            if (key_id == HAL_KEY_3 && is_long) {
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            int dir = map_key_to_step(key_id);
            if (is_long) {
                int target_ch = pp_book_current_chapter_index(s_app.doc) + dir;
                if (pp_book_jump_chapter(s_app.doc, target_ch, hal_display_width(), hal_display_height(),
                                         &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                }
            } else {
                bool moved = (dir > 0)
                    ? pp_book_next_page(s_app.doc, hal_display_width(), hal_display_height(), &s_app.cfg, &s_app.cur_page)
                    : pp_book_prev_page(s_app.doc, hal_display_width(), hal_display_height(), &s_app.cfg, &s_app.cur_page);
                if (moved) {
                    track_reading_activity_delta(1);
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                    paint_current_view(decide_reader_flip_mode(), false);
                }
            }
            break;
        }

        case PP_VIEW_READER_MENU:
            if (key_id == HAL_KEY_2) {
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else {
                int delta = map_key_to_step(key_id) * 2;
                int nsz = (int)s_app.cfg.style.font_size_px + delta;
                if (nsz >= 20 && nsz <= 48) {
                    s_app.cfg.style.font_size_px = (uint8_t)nsz;
                    (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                                 &s_app.cfg, &s_app.cur_page);
                    sync_page_excerpt_underlines();
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                }
            }
            break;

        case PP_VIEW_FONT_SETTINGS:
            if (key_id == HAL_KEY_2) {
                if (is_long) apply_font_panel_and_return();
                else cycle_font_panel_row(s_app.font_focus_row);
            } else if (key_id == HAL_KEY_1 && is_long) {
                s_app.font_panel_tab = (uint8_t)(1U - s_app.font_panel_tab);
                s_app.font_focus_row = 0;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (key_id == HAL_KEY_3 && is_long) {
                int np = (s_app.cfg.active_preset + 1) % PP_PRESET_COUNT;
                apply_preset_slot(np);
            } else {
                int step = map_key_to_step(key_id);
                s_app.font_focus_row = (uint8_t)((s_app.font_focus_row + 5 + step) % 5);
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            break;

        case PP_VIEW_FOOTNOTE_POPOVER:
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            break;

        case PP_VIEW_DICT_POPOVER:
            if (key_id == HAL_KEY_1 && s_app.dict_res.active_idx + 1 < s_app.dict_res.count) {
                s_app.dict_res.active_idx++;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (key_id == HAL_KEY_3 && s_app.dict_res.active_idx > 0) {
                s_app.dict_res.active_idx--;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else {
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            break;

        case PP_VIEW_EXCERPT_POPOVER:
            if (key_id == HAL_KEY_2) {
                save_selected_sentence_excerpt();
            } else {
                int step = map_key_to_step(key_id);
                int mode = is_long ? (step * 2) : step;
                if (pp_typeset_step_sentence(&s_app.cur_page, s_app.exc_sel_start, s_app.exc_sel_end,
                                             mode, &s_app.exc_sel_start, &s_app.exc_sel_end)) {
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                }
            }
            break;

        case PP_VIEW_READING_STATS:
            if (key_id == HAL_KEY_2) {
                if (s_app.stats_return_view == PP_VIEW_READER && s_app.doc) {
                    sync_page_excerpt_underlines();
                    s_app.view = PP_VIEW_READER;
                } else {
                    scan_library_dir();
                    s_app.view = PP_VIEW_LIBRARY;
                }
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (is_long || s_app.stats_tab == 0) {
                s_app.stats_tab = (uint8_t)(1U - s_app.stats_tab);
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else {
                int step = map_key_to_step(key_id);
                int per_page = (hal_display_height() < 800) ? 2 : 4;
                int total_pages = (s_app.excerpt_count + per_page - 1) / per_page;
                if (total_pages < 1) total_pages = 1;
                s_app.excerpt_page = (s_app.excerpt_page + total_pages + step) % total_pages;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            break;

        case PP_VIEW_IMAGE_LIGHTBOX:
            if (key_id == HAL_KEY_2) {
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else {
                s_app.lightbox_zoom_2x = !s_app.lightbox_zoom_2x;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
            break;

        case PP_VIEW_TOC: {
            int n_ch = pp_book_chapter_count(s_app.doc);
            if (key_id == HAL_KEY_2) {
                if (pp_book_jump_chapter(s_app.doc, s_app.toc_focus_idx,
                                         hal_display_width(), hal_display_height(),
                                         &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                }
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (n_ch > 0) {
                int step = map_key_to_step(key_id);
                if (is_long) s_app.toc_focus_idx = (step < 0) ? 0 : (n_ch - 1);
                else s_app.toc_focus_idx = (s_app.toc_focus_idx + n_ch + step) % n_ch;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            break;
        }

        case PP_VIEW_LIBRARY: {
            int total = s_app.lib_count + (s_app.has_resume_card ? 1 : 0);
            if (key_id == HAL_KEY_2) {
                if (is_long) {
                    s_app.settings_return_view = PP_VIEW_LIBRARY;
                    s_app.view = PP_VIEW_SETTINGS;
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else if (s_app.has_resume_card && s_app.lib_focus_idx == 0) {
                    if (open_book_at_path(s_app.resume_anchor.book_path, true)) {
                        paint_current_view(EPD_REFRESH_FULL_GC16, false);
                    }
                } else {
                    int idx = s_app.has_resume_card ? (s_app.lib_focus_idx - 1) : s_app.lib_focus_idx;
                    if (idx >= 0 && idx < s_app.lib_count) {
                        const lib_item_t *it = &s_app.lib_items[idx];
                        if (it->is_dir) {
                            char next_rel[PP_MAX_PATH];
                            if (s_app.cur_rel_dir[0]) snprintf(next_rel, sizeof(next_rel), "%s/%s", s_app.cur_rel_dir, it->name);
                            else snprintf(next_rel, sizeof(next_rel), "%s", it->name);
                            strncpy(s_app.cur_rel_dir, next_rel, sizeof(s_app.cur_rel_dir) - 1);
                            s_app.lib_focus_idx = 0;
                            scan_library_dir();
                            paint_current_view(EPD_REFRESH_FULL_GC16, false);
                        } else if (open_book_at_path(it->full_path, true)) {
                            paint_current_view(EPD_REFRESH_FULL_GC16, false);
                        }
                    }
                }
            } else if (key_id == HAL_KEY_1 && is_long) {
                if (s_app.cur_rel_dir[0]) {
                    char *slash = strrchr(s_app.cur_rel_dir, '/');
                    if (slash) *slash = '\0'; else s_app.cur_rel_dir[0] = '\0';
                    s_app.lib_focus_idx = 0;
                    scan_library_dir();
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else {
                    open_reading_stats_view(PP_VIEW_LIBRARY, 0);
                }
            } else if (key_id == HAL_KEY_3 && is_long) {
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (total > 0) {
                int step = map_key_to_step(key_id);
                s_app.lib_focus_idx = (s_app.lib_focus_idx + total + step) % total;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            break;
        }

        case PP_VIEW_SETTINGS:
            if (key_id == HAL_KEY_2) {
                cycle_setting_row(s_app.setting_focus_idx, 0);
            } else {
                int step = map_key_to_step(key_id);
                s_app.setting_focus_idx = (uint8_t)((s_app.setting_focus_idx + 6 + step) % 6);
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            break;

        case PP_VIEW_WIFI_TRANSFER:
            if (key_id == HAL_KEY_2) stop_wifi_transfer_view();
            break;

        case PP_VIEW_USB_MSC:
            if (key_id == HAL_KEY_2) stop_usb_msc_view();
            break;

        default:
            break;
    }
}

static void handle_touch_tap(uint16_t x, uint16_t y) {
    const int cw = hal_display_width();
    const int ch = hal_display_height();

    if (s_app.show_onboarding) {
        s_app.show_onboarding     = false;
        s_app.cfg.first_boot_done = true;
        (void)pp_store_save_config(&s_app.cfg);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }

    if (s_app.view == PP_VIEW_LIBRARY) {
        s_app.banner_msg[0] = '\0';
        if (y < 64) {
            if (s_app.cur_rel_dir[0]) {
                char *slash = strrchr(s_app.cur_rel_dir, '/');
                if (slash) *slash = '\0'; else s_app.cur_rel_dir[0] = '\0';
                s_app.lib_focus_idx = 0;
                scan_library_dir();
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            if (x >= cw - 320 && x <= cw - 170) {
                open_reading_stats_view(PP_VIEW_LIBRARY, 0);
                return;
            }
        }
        if (y >= ch - 76) {
            int per_page = lib_rows_per_page(ch);
            int total_pages = (s_app.lib_count + per_page - 1) / per_page;
            if (x < cw / 3 && s_app.lib_page > 0) {
                s_app.lib_page--;
                s_app.lib_focus_idx = (s_app.has_resume_card ? 1 : 0) + s_app.lib_page * per_page;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (x > (cw * 2) / 3) {
                s_app.settings_return_view = PP_VIEW_LIBRARY;
                s_app.view = PP_VIEW_SETTINGS;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (s_app.lib_page + 1 < total_pages) {
                s_app.lib_page++;
                s_app.lib_focus_idx = (s_app.has_resume_card ? 1 : 0) + s_app.lib_page * per_page;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }

        int cur_y = 68;
        if (s_app.has_resume_card) {
            int card_h = (ch < 800) ? 144 : 164;
            if (y >= cur_y && y < cur_y + card_h + 10) {
                if (open_book_at_path(s_app.resume_anchor.book_path, true)) {
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                }
                return;
            }
            cur_y += card_h + 16;
        }
        if (s_app.empty_sd_card) {
            if (y >= cur_y && y < cur_y + 100) {
                if (x < cw / 2) start_wifi_transfer_view();
                else start_usb_msc_view();
                return;
            }
            cur_y += 106;
        }
        int per_page = lib_rows_per_page(ch);
        int avail_h = (ch - 76) - cur_y;
        if (avail_h / PP_LIST_ROW_MIN_H < per_page && avail_h >= PP_LIST_ROW_MIN_H) {
            per_page = avail_h / PP_LIST_ROW_MIN_H;
        }
        int row_h = avail_h / (per_page > 0 ? per_page : 1);
        if (row_h > 0 && y >= cur_y) {
            int r = (y - cur_y) / row_h;
            int idx = s_app.lib_page * per_page + r;
            if (idx >= 0 && idx < s_app.lib_count) {
                const lib_item_t *it = &s_app.lib_items[idx];
                if (it->is_dir) {
                    char next_rel[PP_MAX_PATH];
                    if (s_app.cur_rel_dir[0]) snprintf(next_rel, sizeof(next_rel), "%s/%s", s_app.cur_rel_dir, it->name);
                    else snprintf(next_rel, sizeof(next_rel), "%s", it->name);
                    strncpy(s_app.cur_rel_dir, next_rel, sizeof(s_app.cur_rel_dir) - 1);
                    s_app.lib_focus_idx = 0;
                    scan_library_dir();
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else if (open_book_at_path(it->full_path, true)) {
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                }
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_READER) {
        // 1. 优先命中页内脚注角标 (>=48x48 外扩热区)
        for (uint8_t i = 0; i < s_app.cur_page.footnote_count; ++i) {
            if (rect_contains(s_app.cur_page.footnotes[i].hitbox, x, y)) {
                const char *txt = pp_book_get_footnote(s_app.doc, s_app.cur_page.footnotes[i].footnote_id);
                if (txt && txt[0]) {
                    strncpy(s_app.active_footnote, txt, sizeof(s_app.active_footnote) - 1);
                    s_app.view = PP_VIEW_FOOTNOTE_POPOVER;
                    paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
                    return;
                }
            }
        }
        // 2. 命中页面内嵌插图 -> 进入 1216×684 横屏看图灯箱
        for (uint8_t i = 0; i < s_app.cur_page.image_count; ++i) {
            const pp_placed_image_t *im = &s_app.cur_page.images[i];
            pp_rect_t ir = { im->x, im->y, (int16_t)im->w, (int16_t)im->h };
            if (rect_contains(ir, x, y)) {
                s_app.lightbox_zip_idx = im->zip_entry_idx;
                strncpy(s_app.lightbox_caption, im->caption, sizeof(s_app.lightbox_caption) - 1);
                s_app.lightbox_zoom_2x = false;
                s_app.view = PP_VIEW_IMAGE_LIGHTBOX;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
        }
        // 3. 阅读页三段触控热区：左 25% / 中 50% / 右 25%（180° 左手自动镜像）
        int flip_dir = 0;
        if (x < cw / 4) flip_dir = -1;
        else if (x > (cw * 3) / 4) flip_dir = 1;
        if (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L) flip_dir = -flip_dir;

        if (flip_dir != 0) {
            bool moved = (flip_dir > 0)
                ? pp_book_next_page(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page)
                : pp_book_prev_page(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page);
            if (moved) {
                track_reading_activity_delta(1);
                sync_page_excerpt_underlines();
                save_active_book_progress();
                paint_current_view(decide_reader_flip_mode(), false);
            }
        } else {
            s_app.view = PP_VIEW_READER_MENU;
            paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
        }
        return;
    }

    if (s_app.view == PP_VIEW_FOOTNOTE_POPOVER) {
        s_app.view = PP_VIEW_READER;
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }

    if (s_app.view == PP_VIEW_DICT_POPOVER) {
        int ph = ch < 800 ? 260 : 340;
        int py = ch - ph;
        if (y < py) {
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        if (y >= py + 8 && y <= py + 64) {
            const pp_dict_match_t *cur = &s_app.dict_res.candidates[s_app.dict_res.active_idx];
            if (x >= cw - 368 && x < cw - 280 && s_app.dict_res.active_idx + 1 < s_app.dict_res.count) {
                s_app.dict_res.active_idx++;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (x >= cw - 280 && x < cw - 192 && s_app.dict_res.active_idx > 0) {
                s_app.dict_res.active_idx--;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (x >= cw - 192 && x < cw - 108) {
                open_excerpt_popover_at_glyph(cur->glyph_start);
            } else if (x >= cw - 108) {
                char note[640];
                snprintf(note, sizeof(note), "【%s】%s：%s", cur->headword, cur->phonetic, cur->definition);
                refresh_pmu_snapshot();
                (void)pp_store_append_clipping(pp_book_title(s_app.doc), pp_book_chapter_title(s_app.doc),
                                               pp_book_progress_pct(s_app.doc), note, &s_app.pmu);
                sync_page_excerpt_underlines();
                snprintf(s_app.toast_msg, sizeof(s_app.toast_msg), "✓ 已记入摘录簿与 读书摘录.md");
                s_app.toast_expire_ms = hal_uptime_ms() + 1800ULL;
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_EXCERPT_POPOVER) {
        int ph = ch < 800 ? 292 : 368;
        int py = ch - ph;
        if (y < py) {
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        int ry1 = py + ph - 128;
        int ry2 = py + ph - 66;
        if (y >= ry1 - 4 && y < ry2 - 4) {
            static const int modes[5] = { -1, -2, 0, 2, 1 };
            int col = ((int)x - 24) * 5 / (cw - 48);
            if (col < 0) col = 0;
            if (col > 4) col = 4;
            if (pp_typeset_step_sentence(&s_app.cur_page, s_app.exc_sel_start, s_app.exc_sel_end,
                                         modes[col], &s_app.exc_sel_start, &s_app.exc_sel_end)) {
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
        } else if (y >= ry2 - 4) {
            int left_w = ((cw - 60) * 2) / 5;
            if (x < 24 + left_w + 6) {
                open_reading_stats_view(PP_VIEW_READER, 1);
            } else {
                save_selected_sentence_excerpt();
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_READING_STATS) {
        if (y < 64) {
            if (s_app.stats_return_view == PP_VIEW_READER && s_app.doc) {
                sync_page_excerpt_underlines();
                s_app.view = PP_VIEW_READER;
            } else {
                scan_library_dir();
                s_app.view = PP_VIEW_LIBRARY;
            }
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        if (y >= 72 && y < 134) {
            s_app.stats_tab = (x < cw / 2) ? 0 : 1;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        int footer_y = ch - 76;
        if (s_app.stats_tab == 0) {
            if (y >= footer_y && x >= cw - 292) {
                s_app.cfg.sleep_screen_style =
                    (s_app.cfg.sleep_screen_style == PP_SLEEP_READING_HEATMAP)
                        ? PP_SLEEP_RETAIN_PAGE
                        : PP_SLEEP_READING_HEATMAP;
                (void)pp_store_save_config(&s_app.cfg);
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        int per_page = (ch < 800) ? 2 : 4;
        int total_pages = (s_app.excerpt_count + per_page - 1) / per_page;
        if (total_pages < 1) total_pages = 1;
        if (y >= footer_y) {
            if (x < cw / 3 && s_app.excerpt_page > 0) {
                s_app.excerpt_page--;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (x > (cw * 2) / 3 && s_app.excerpt_page + 1 < total_pages) {
                s_app.excerpt_page++;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (s_app.excerpt_count > 0 && y >= 142 && y < footer_y) {
            int card_h = (footer_y - 142 - 10 * per_page) / per_page;
            int slot   = (y - 142) / (card_h + 10);
            int idx    = s_app.excerpt_page * per_page + slot;
            int rel_y  = y - (142 + slot * (card_h + 10));
            if (slot >= 0 && slot < per_page && idx >= 0 && idx < s_app.excerpt_count && rel_y >= 0 && rel_y < 54) {
                if (x >= cw - 222 && x < cw - 118) {
                    jump_to_saved_excerpt(&s_app.excerpt_list[idx]);
                } else if (x >= cw - 118) {
                    (void)pp_store_delete_excerpt(s_app.excerpt_list[idx].id);
                    s_app.excerpt_count = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
                    (void)pp_store_load_stats_overview(&s_app.pmu, &s_app.stats_ov);
                    sync_page_excerpt_underlines();
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                }
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_READER_MENU) {
        const bool has_undo = s_app.jump_undo.valid;
        const int  mh = (ch < 800) ? (has_undo ? 380 : 330) : (has_undo ? 512 : 456);
        const int  my = ch - mh;
        if (y < my) {
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        int ry = my + 14;
        if (has_undo) {
            if (y >= ry && y < ry + 56) {
                if (pp_book_restore_jump(s_app.doc, &s_app.jump_undo, cw, ch, &s_app.cfg, &s_app.cur_page)) {
                    s_app.jump_undo.valid = false;
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                }
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            ry += 62;
        }
        int r1_h = (ch < 800) ? 62 : 76;
        if (y >= ry && y < ry + r1_h) {
            // Row 1: [◀上章] [-5页]  %  [+5页] [下章▶]
            int cur_ch = pp_book_current_chapter_index(s_app.doc);
            if (x < cw / 5) {
                if (pp_book_jump_chapter(s_app.doc, cur_ch - 1, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page))
                    save_active_book_progress();
            } else if (x < (cw * 2) / 5) {
                (void)pp_book_step_pages(s_app.doc, -5, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page);
                save_active_book_progress();
            } else if (x >= (cw * 4) / 5) {
                if (pp_book_jump_chapter(s_app.doc, cur_ch + 1, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page))
                    save_active_book_progress();
            } else if (x >= (cw * 3) / 5) {
                (void)pp_book_step_pages(s_app.doc, 5, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page);
                save_active_book_progress();
            }
            sync_page_excerpt_underlines();
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        ry += r1_h + 14;
        if (y >= ry && y < ry + r1_h) {
            // Row 2: [A-] [A+] [方向旋转]
            if (x >= 156 && x < 256 && s_app.cfg.style.font_size_px > 20) {
                s_app.cfg.style.font_size_px -= 2;
                (void)pp_book_layout_current(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page);
                sync_page_excerpt_underlines();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (x >= 256 && x < 356 && s_app.cfg.style.font_size_px < 48) {
                s_app.cfg.style.font_size_px += 2;
                (void)pp_book_layout_current(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page);
                sync_page_excerpt_underlines();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (x >= 356) {
                cycle_orientation_and_relayout();
            }
            return;
        }
        ry += r1_h + 14;
        if (y >= ry && y < ry + r1_h) {
            // Row 3: 打开字体与版式精调面板
            s_app.pending_style = s_app.cfg.style;
            if (hal_storage_is_mounted()) {
                char fonts_dir[PP_MAX_PATH];
                snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
                pp_font_scan_directory(fonts_dir);
            }
            s_app.view = PP_VIEW_FONT_SETTINGS;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        ry += r1_h + 14;
        if (y >= ry && y < ry + r1_h + 10) {
            // Row 4: [目录] [摘录] [全刷] [设置] [书架]
            int col = ((int)x - 24) * 5 / (cw - 48);
            if (col < 0) col = 0;
            if (col > 4) col = 4;
            if (col == 0) {
                s_app.toc_focus_idx = pp_book_current_chapter_index(s_app.doc);
                s_app.view = PP_VIEW_TOC;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (col == 1) {
                open_excerpt_popover_at_glyph(0);
            } else if (col == 2) {
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (col == 3) {
                s_app.settings_return_view = PP_VIEW_READER;
                s_app.view = PP_VIEW_SETTINGS;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else {
                save_active_book_progress();
                scan_library_dir();
                s_app.view = PP_VIEW_LIBRARY;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_FONT_SETTINGS) {
        if (y < 64) {
            if (x > cw - 180) {
                pp_config_t def;
                pp_config_set_defaults(&def);
                s_app.pending_style     = def.style;
                s_app.selected_font_idx = 0;
                pp_font_reset_to_builtin();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else {
                apply_font_panel_and_return();
            }
            return;
        }
        int prev_h = (ch < 800) ? 140 : 232;
        int tab_y  = 76 + prev_h + 12;
        if (y >= tab_y && y < tab_y + 66) {
            s_app.font_panel_tab = (x < cw / 2) ? 0 : 1;
            s_app.font_focus_row = 0;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        int preset_y = ch - 76;
        if (y >= preset_y) {
            int pidx = ((int)x - 24) * 3 / (cw - 48);
            if (pidx >= 0 && pidx < 3) apply_preset_slot(pidx);
            return;
        }
        int rows_top = tab_y + 72;
        if (y >= rows_top && y < preset_y) {
            int r = (y - rows_top) * 5 / (preset_y - rows_top);
            if (r >= 0 && r < 5) {
                s_app.font_focus_row = (uint8_t)r;
                cycle_font_panel_row(r);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_TOC) {
        if (y < 64) {
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        int per_page = (ch < 800) ? 4 : 8;
        int footer_y = ch - 72;
        if (y >= 72 && y < footer_y) {
            int r = (y - 72) * per_page / (footer_y - 72);
            int idx = (s_app.toc_focus_idx / per_page) * per_page + r;
            if (idx >= 0 && idx < pp_book_chapter_count(s_app.doc)) {
                if (pp_book_jump_chapter(s_app.doc, idx, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                }
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_SETTINGS) {
        if (y < 64) {
            if (s_app.settings_return_view == PP_VIEW_READER && s_app.doc) {
                s_app.view = PP_VIEW_READER;
            } else {
                scan_library_dir();
                s_app.view = PP_VIEW_LIBRARY;
            }
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        int footer_y = ch - 64;
        if (y >= 72 && y < footer_y) {
            int r = (y - 72) * 6 / (footer_y - 72);
            if (r >= 0 && r < 6) {
                s_app.setting_focus_idx = (uint8_t)r;
                cycle_setting_row(r, x);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_WIFI_TRANSFER) {
        if (y < 64 || y >= ch - 110) {
            stop_wifi_transfer_view();
        }
        return;
    }

    if (s_app.view == PP_VIEW_USB_MSC) {
        if (y >= ch / 2) {
            stop_usb_msc_view();
        }
        return;
    }

    if (s_app.view == PP_VIEW_IMAGE_LIGHTBOX) {
        if (y < 64) {
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
        } else {
            s_app.lightbox_zoom_2x = !s_app.lightbox_zoom_2x;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
        }
    }
}

/* ---- 公开应用生命周期与主循环入口 / Public Application Entrypoints ---- */

bool pp_app_init(const pp_startup_opts_t *opts) {
    if (!s_app_ptr) {
        s_app_ptr = (pp_app_state_t *)hal_psram_alloc(sizeof(pp_app_state_t));
        if (!s_app_ptr) return false;
    }
    memset(s_app_ptr, 0, sizeof(*s_app_ptr));
    if (opts) s_app.vcom_mv = opts->factory_vcom_mv;

    if (!pp_arenas_init(&s_app.arenas)) return false;
    pp_image_bind_arena(s_app.arenas.image_decode_pool, s_app.arenas.image_decode_cap);
    pp_book_bind_arenas(&s_app.arenas);

    if (!pp_encoding_init(hal_assets_root())) return false;
    if (!pp_font_init(&s_app.arenas)) return false;

    bool sd_ready = hal_storage_mount(hal_sdcard_root());
    if (sd_ready) {
        pp_store_ensure_sd_dirs();
    }

    pp_store_load_config(&s_app.cfg);
    if (opts && opts->safe_mode_recovery) {
        // Crash Guard 触发：清空可能损坏的外置字库引用并停留书架安全模式！
        // Crash Guard recovery: reset external font to built-in and land safely on Bookshelf!
        s_app.cfg.style.font_file[0] = '\0';
        s_app.cfg.style.face_index   = 0;
        pp_font_reset_to_builtin();
        strncpy(s_app.banner_msg,
                "上次打开的文件或字体异常已自动跳过，已恢复内置安全模式",
                sizeof(s_app.banner_msg) - 1);
    }

    hal_display_set_orientation(s_app.cfg.orientation);
    pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);

    char fonts_dir[PP_MAX_PATH] = { 0 }, dicts_dir[PP_MAX_PATH] = { 0 };
    if (sd_ready) {
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts", hal_sdcard_root());
        pp_font_scan_directory(fonts_dir);
        if (!opts || !opts->safe_mode_recovery) {
            hal_boot_set_opening_flag(true);
            pp_font_select_body(fonts_dir, s_app.cfg.style.font_file, s_app.cfg.style.face_index);
        }
        for (int i = 0; i < pp_font_count(); ++i) {
            const pp_font_entry_t *fe = pp_font_get_entry(i);
            if (strcmp(fe->file_name, s_app.cfg.style.font_file) == 0 &&
                fe->face_index == s_app.cfg.style.face_index) {
                s_app.selected_font_idx = i;
                break;
            }
        }
    }
    (void)pp_dict_init(hal_assets_root(), sd_ready ? dicts_dir : NULL);

    refresh_pmu_snapshot();
    s_app.last_activity_ms = hal_uptime_ms();

    // 二级低电检查：若开机已 <= 3% 且未充电，直接展示安全提示并断电护池。
    if (!s_app.pmu.is_charging && s_app.pmu.battery_percent > 0 && s_app.pmu.battery_percent <= 3) {
        trigger_critical_low_battery_cutoff();
        return true;
    }

    scan_library_dir();

    // 正常冷启动：若存在上次阅读会话则 <800ms 直达上次阅读页；无记录且无卡则直开《墨简·上手手札》！
    // Cold boot fast-resume: jump straight to last book (<800ms), or open built-in Welcome Guide on first boot.
    if (!(opts && opts->safe_mode_recovery)) {
        if (s_app.has_resume_card && open_book_at_path(s_app.resume_anchor.book_path, true)) {
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return true;
        }
        if (!s_app.cfg.first_boot_done && s_app.lib_count == 1 &&
            strstr(s_app.lib_items[0].full_path, "welcome_guide.epub") != NULL) {
            if (open_book_at_path(s_app.lib_items[0].full_path, false)) {
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return true;
            }
        }
    }

    hal_boot_set_opening_flag(false);
    s_app.view = PP_VIEW_LIBRARY;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
    return true;
}

void pp_app_step_event(const hal_input_event_t *evt) {
    if (!s_app_ptr) return;
    uint64_t now = hal_uptime_ms();

    // 首屏稳定渲染满 2000ms 后清除 RTC_NOINIT 崩溃守卫哨兵。
    if (s_app.opening_guard_active && now >= s_app.opening_guard_clear_ms) {
        hal_boot_set_opening_flag(false);
        s_app.opening_guard_active = false;
    }

    // 自动消散顶部免打扰摘录微提示
    if (s_app.toast_msg[0] && now >= s_app.toast_expire_ms) {
        s_app.toast_msg[0] = '\0';
        if (s_app.view == PP_VIEW_READER) {
            paint_current_view(EPD_REFRESH_FAST_DU, false);
        }
    }

    // 周期巡检 PMU 3% 临界低电断电保护与无线传书 5 分钟超时看门狗
    refresh_pmu_snapshot();
    if (!s_app.pmu.is_charging && s_app.pmu.battery_percent > 0 && s_app.pmu.battery_percent <= 3 &&
        s_app.view != PP_VIEW_LOW_BATTERY_CUTOFF) {
        trigger_critical_low_battery_cutoff();
        return;
    }

    if (s_app.view == PP_VIEW_WIFI_TRANSFER) {
        uint32_t rem = 0;
        char status_line[128] = { 0 };
        if (!hal_wifi_portal_poll(&rem, status_line, sizeof(status_line))) {
            stop_wifi_transfer_view();
            return;
        }
        bool changed = (status_line[0] && strcmp(status_line, s_app.wifi_status_line) != 0);
        if (status_line[0]) strncpy(s_app.wifi_status_line, status_line, sizeof(s_app.wifi_status_line) - 1);
        s_app.wifi_remain_sec = rem;
        if (changed) {
            paint_current_view(EPD_REFRESH_FAST_DU, false);
        }
        s_app.last_activity_ms = now;
    }

    if (!evt || evt->type == INPUT_EVT_NONE) {
        // 无操作超时自动进入休眠（无线传书与 USB U 盘期间不休眠）
        if (s_app.cfg.sleep_timeout_min > 0 &&
            s_app.view != PP_VIEW_SLEEP &&
            s_app.view != PP_VIEW_WIFI_TRANSFER &&
            s_app.view != PP_VIEW_USB_MSC &&
            s_app.view != PP_VIEW_LOW_BATTERY_CUTOFF) {
            uint64_t limit_ms = (uint64_t)s_app.cfg.sleep_timeout_min * 60000ULL;
            if (now - s_app.last_activity_ms >= limit_ms) {
                enter_sleep_flow();
                s_app.last_activity_ms = hal_uptime_ms();
            }
        }
        return;
    }

    s_app.last_activity_ms = now;

    switch (evt->type) {
        case INPUT_EVT_KEY_SHORT:
            handle_key_event(evt->key_id, false);
            break;

        case INPUT_EVT_KEY_LONG:
            if (s_app.view == PP_VIEW_FONT_SETTINGS && s_app.cfg.active_preset >= 0 &&
                evt->key_id == HAL_KEY_3) {
                // 长按预设槽覆盖保存当前满意参数！
                int p = s_app.cfg.active_preset;
                s_app.cfg.presets[p].font_size_px      = s_app.pending_style.font_size_px;
                s_app.cfg.presets[p].weight_level      = s_app.pending_style.weight_level;
                s_app.cfg.presets[p].contrast_mode     = s_app.pending_style.contrast_mode;
                s_app.cfg.presets[p].letter_spacing_px = s_app.pending_style.letter_spacing_px;
                s_app.cfg.presets[p].line_height_x100  = s_app.pending_style.line_height_x100;
                s_app.cfg.presets[p].para_spacing_x100 = s_app.pending_style.para_spacing_x100;
                s_app.cfg.presets[p].margin_h_px       = s_app.pending_style.margin_h_px;
                (void)pp_store_save_config(&s_app.cfg);
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else {
                handle_key_event(evt->key_id, true);
            }
            break;

        case INPUT_EVT_TOUCH_TAP:
            handle_touch_tap(evt->x, evt->y);
            break;

        case INPUT_EVT_TOUCH_LONG:
            // 正文长按 >= 420ms：优先触发离线词典查词，无匹配词条则直接开启智能自然句摘录！
            if (s_app.view == PP_VIEW_READER) {
                int gidx = pp_typeset_hit_glyph(&s_app.cur_page, evt->x, evt->y);
                if (gidx >= 0) {
                    if (pp_dict_lookup_on_page(&s_app.cur_page, gidx, &s_app.dict_res)) {
                        s_app.view = PP_VIEW_DICT_POPOVER;
                        paint_current_view(EPD_REFRESH_FAST_DU, false);
                    } else {
                        open_excerpt_popover_at_glyph(gidx);
                    }
                }
            }
            break;

        case INPUT_EVT_TOUCH_SWIPE_L:
        case INPUT_EVT_TOUCH_SWIPE_R:
            if (s_app.view == PP_VIEW_READER) {
                int dir = (evt->type == INPUT_EVT_TOUCH_SWIPE_L) ? 1 : -1;
                if (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L) dir = -dir;
                bool moved = (dir > 0)
                    ? pp_book_next_page(s_app.doc, hal_display_width(), hal_display_height(), &s_app.cfg, &s_app.cur_page)
                    : pp_book_prev_page(s_app.doc, hal_display_width(), hal_display_height(), &s_app.cfg, &s_app.cur_page);
                if (moved) {
                    track_reading_activity_delta(1);
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                    paint_current_view(decide_reader_flip_mode(), false);
                }
            }
            break;

        case INPUT_EVT_USB_UNPLUGGED:
            if (s_app.view == PP_VIEW_USB_MSC) {
                stop_usb_msc_view();
            }
            break;

        default:
            break;
    }
}

void pp_app_run_loop(void) {
    if (!s_app_ptr) return;
    for (;;) {
        uint32_t wait_ms = (s_app.view == PP_VIEW_WIFI_TRANSFER || s_app.toast_msg[0]) ? 500U : 2000U;
        hal_input_event_t evt = { 0 };
        (void)hal_input_wait_event(&evt, wait_ms);
        pp_app_step_event(&evt);
    }
}

pp_view_t pp_app_current_view(void) { return s_app_ptr ? s_app.view : PP_VIEW_LIBRARY; }
const pp_config_t *pp_app_config(void) {
    static pp_config_t s_fallback_cfg;
    return s_app_ptr ? &s_app.cfg : &s_fallback_cfg;
}

void pp_app_shutdown(void) {
    if (s_app_ptr && s_app.doc) {
        pp_book_close(s_app.doc);
        s_app.doc = NULL;
    }
    pp_dict_shutdown();
    pp_font_shutdown();
    pp_encoding_shutdown();
    if (s_app_ptr) {
        pp_arenas_free(&s_app.arenas);
        hal_psram_free(s_app_ptr);
        s_app_ptr = NULL;
    }
}
