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
    bool     has_subdirs;              ///< 文件夹内是否包含子目录 / Whether folder contains subdirectories
    bool     is_builtin;
    bool     meta_loaded;              ///< 是否已按需惰性读取元数据 / Lazy metadata peek done
    bool     is_favorite;              ///< 是否已加入收藏 / Bookmarked favorite
    uint32_t sub_count;                ///< 文件夹内书籍数 / Book count inside folder
    uint32_t sub_unread_count;         ///< 文件夹内未读书籍数 / Unread book count inside folder
    uint32_t sub_fav_count;            ///< 文件夹内收藏书籍数 / Favorite book count inside folder
    uint32_t crc32;
    uint32_t read_min;                 ///< 累计阅读分钟数 / Cumulative reading minutes
    int64_t  mtime_sec;                ///< 文件修改时间戳（用于添加时间排序） / File mtime for sorting
    char     updated_at[20];           ///< ORD-1 最近阅读时间 YYYY-MM-DDTHH:MM / Last read timestamp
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
    bool                safe_mode_active;
    bool                safe_mode_font_suppressed; ///< 安全模式临时抑制外置字体，避免休眠覆盖原 SD 配置 / Font suppressed by Safe Mode

    // 书架与目录状态 / Bookshelf & TOC state
    char                cur_rel_dir[PP_MAX_PATH]; // "" 表示根 /Books / Empty means root /Books
    lib_item_t          lib_items[MAX_LIB_ITEMS];
    int                 lib_count;
    uint16_t            lib_view_idx[MAX_LIB_ITEMS]; ///< 当前筛选视图对应的 lib_items 下标 / Filtered view index map
    int                 lib_view_count;
    bool                lib_filter_unread;           ///< true: 书架仅显示未读书籍与目录 / Filter bookshelf to unread books
    bool                lib_filter_favorite;         ///< true: 书架仅显示收藏书籍与目录 / Filter bookshelf to favorites
    int                 lib_focus_idx;
    int                 lib_page;
    uint32_t            lib_fav_crcs[PP_MAX_BOOK_RECORDS];
    int                 lib_fav_count;
    pp_reading_anchor_t resume_anchor;
    bool                has_resume_card;
    bool                empty_sd_card;
    char                banner_msg[128];

    // 阅读器会话状态与时长累加器 / Reader session & reading-time accumulator
    pp_book_doc_t      *doc;
    pp_typeset_page_t   cur_page;
    uint8_t             underline_mask[PP_PAGE_MAX_GLYPHS];
    pp_jump_anchor_t    jump_undo;
    uint16_t            flips_since_gc16;
    bool                show_onboarding;
    bool                show_credits;
    char                toast_msg[96];
    uint64_t            toast_expire_ms;
    uint64_t            read_tick_ms;
    uint64_t            unsaved_read_ms;
    uint32_t            unsaved_pages;
    bool                progress_dirty;
    uint64_t            progress_dirty_since_ms;
    uint16_t            progress_dirty_flips;
    uint32_t            book_total_read_sec;
    uint32_t            book_read_sessions;
    bool                book_stats_seeded;
    bool                prefetch_pending;

    // 脚注、离线词典、智能选句摘录与看图灯箱状态 / Footnote, dictionary, excerpt & lightbox state
    char                active_footnote[512];
    pp_dict_result_t    dict_res;
    int                 long_press_glyph; ///< 最近一次长按命中的字形下标 / Last long-pressed glyph index
    int                 exc_sel_start;
    int                 exc_sel_end;
    uint16_t            lightbox_zip_idx;
    char                lightbox_caption[128];
    bool                lightbox_zoom_2x;

    // 阅读记录、26 周热力图与摘录簿面板状态 / Reading stats, 26-week heatmap & excerpts state
    uint8_t             stats_tab; // 0: 阅读记录与热力图, 1: 金句摘录簿
    int                 excerpt_page;
    int                 excerpt_focus_idx;
    int                 excerpt_count;
    pp_excerpt_t        excerpt_list[PP_MAX_PAGE_EXCERPTS];
    uint32_t            book_excerpt_cache_crc;
    bool                book_excerpt_cache_valid;
    int                 book_excerpt_count;
    pp_excerpt_t        book_excerpt_cache[PP_MAX_PAGE_EXCERPTS];
    pp_stats_overview_t stats_ov;

    // 面板与目录分页状态 / Panel & TOC pagination state
    uint8_t             font_panel_tab; // 0: 字体与黑度, 1: 间距与预设
    uint8_t             font_focus_row;
    int                 selected_font_idx;
    bool                fonts_scanned; ///< 是否已完成 /sdcard/Fonts 全目录惰性扫描 / Lazy /Fonts scan completed
    int                 toc_focus_idx;
    uint8_t             setting_focus_idx;
    uint8_t             setting_page; // 0: 基础 (1/3), 1: 显示 (2/3), 2: 设备 (3/3)
    bool                reset_prefs_armed;

    // 本章关键词检索状态 / Active chapter keyword search state
    char                search_query[48];
    int                 search_hit_count;
    int                 search_hit_page;
    int                 search_focus_idx;
    pp_search_hit_t     search_hits[16];

    // 无线传书状态 / On-demand Wi-Fi portal state
    char                wifi_ssid[64];
    char                wifi_pwd[64];
    char                wifi_url[96];
    char                wifi_pin[12];
    bool                wifi_is_sta;
    uint32_t            wifi_remain_sec;
    char                wifi_status_line[128];

    // 电源、自动休眠、自动旋转防抖、防误触保护与开机 Crash Guard 计时
    // Power, sleep, auto-rotation debounce, key guard & Crash Guard timers
    hal_pmu_status_t    pmu;
    bool                pmu_valid;
    uint64_t            last_pmu_poll_ms;
    uint64_t            last_activity_ms;
    uint64_t            opening_guard_clear_ms;
    bool                opening_guard_active;
    uint64_t            lib_key2_guard_until_ms;
    uint64_t            dict_dismiss_guard_until_ms;
    uint16_t            dict_open_x;
    uint16_t            dict_open_y;
    bool                dict_open_has_pos;
    epd_orientation_t   auto_rot_cand;
    uint64_t            auto_rot_since_ms;
    uint64_t            last_auto_rot_poll_ms;
    bool                auto_rot_pending;

    // 驻留 PSRAM 的共享复用工作缓冲（彻底消除主任务栈上数 KB 临时数组）
    // Reusable PSRAM scratch buffers to keep multi-KB arrays off the main task stack
    char                scratch_page_utf8[4096];
    uint16_t            scratch_byte_to_glyph[4096];
    char                scratch_clean_needle[512];
    uint8_t             scratch_cover_4bpp[PP_COVER_THUMB_BYTES];
} pp_app_state_t;

static pp_app_state_t *s_app_ptr = NULL;
#define s_app (*s_app_ptr)

static void ensure_fonts_scanned(void);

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
        case EPD_ORIENT_0_PORTRAIT:      return "0° 竖屏右手";
        case EPD_ORIENT_90_LANDSCAPE_R:  return "90° 横屏右柄";
        case EPD_ORIENT_180_PORTRAIT_L:  return "180° 竖屏左手";
        case EPD_ORIENT_270_LANDSCAPE_L: return "270° 横屏左柄";
        default:                         return "0° 竖屏右手";
    }
}

// PMU 采样节流：热路径输入事件 15 秒内复用快照，0 I2C 阻塞；空闲定时巡检与关键动作传 force=true。
// Throttle PMU I2C polling on active input events (15s window); force refresh on idle ticks & critical paths.
static void refresh_pmu_snapshot_ex(bool force) {
    uint64_t now = hal_uptime_ms();
    if (!force && s_app.last_pmu_poll_ms != 0 &&
        now >= s_app.last_pmu_poll_ms &&
        (now - s_app.last_pmu_poll_ms) < 15000ULL) {
        return;
    }
    s_app.last_pmu_poll_ms = now ? now : 1ULL;
    if (hal_pmu_get_status(&s_app.pmu)) {
        s_app.pmu_valid = true;
    } else {
        s_app.pmu_valid           = false;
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

static void refresh_pmu_snapshot(void) {
    refresh_pmu_snapshot_ex(true);
}

static void show_toast(const char *msg, uint64_t duration_ms) {
    if (!msg) return;
    snprintf(s_app.toast_msg, sizeof(s_app.toast_msg), "%s", msg);
    s_app.toast_expire_ms = hal_uptime_ms() + duration_ms;
}

/* ---- 书架扫描（轻量瞬时扫描 + 可见页惰性元数据提取，杜绝大卡开机卡死） ---- */
/* ---- Bookshelf Scanner (Fast Boot Scan + Lazy Visible-Page Metadata Peeking) ---- */

static void inspect_folder_books(const char *dir_path, const char *rel_dir,
                                 const pp_book_record_t *prog_recs, int prog_cnt,
                                 const uint32_t *fav_crcs, int fav_cnt, bool hash_for_fav,
                                 uint32_t *out_total, uint32_t *out_unread,
                                 uint32_t *out_fav, bool *out_has_subdirs) {
    uint32_t total = 0, unread = 0, fav = 0;
    bool has_subdirs = false;
    DIR *d = opendir(dir_path);
    if (d) {
        int inspected = 0;
        struct dirent *e;
        while ((e = readdir(d)) != NULL && inspected < 512) {
            inspected++;
            if (e->d_name[0] == '.') continue;
            char child_full[PP_MAX_PATH];
            int n = snprintf(child_full, sizeof(child_full), "%s/%s", dir_path, e->d_name);
            if (n < 0 || (size_t)n >= sizeof(child_full)) continue;
            if (is_book_file(e->d_name)) {
                total++;
                bool has_prog = false;
                uint32_t crc  = 0U;
                char rel_book[PP_MAX_PATH];
                if (rel_dir && rel_dir[0]) {
                    snprintf(rel_book, sizeof(rel_book), "Books/%s/%s", rel_dir, e->d_name);
                } else {
                    snprintf(rel_book, sizeof(rel_book), "Books/%s", e->d_name);
                }
                for (int k = 0; k < prog_cnt; ++k) {
                    if (strcmp(prog_recs[k].rel_path, rel_book) == 0) {
                        crc      = prog_recs[k].book_crc32;
                        has_prog = (prog_recs[k].progress_pct > 0 || prog_recs[k].total_read_sec > 0);
                        break;
                    }
                }
                if (!has_prog) unread++;
                if (fav_cnt > 0) {
                    if (crc == 0U && hash_for_fav) crc = pp_store_book_crc32(child_full);
                    if (crc != 0U) {
                        for (int k = 0; k < fav_cnt; ++k) {
                            if (fav_crcs[k] == crc) {
                                fav++;
                                break;
                            }
                        }
                    }
                }
            } else {
                struct stat cst;
                if (stat(child_full, &cst) == 0 && S_ISDIR(cst.st_mode)) {
                    has_subdirs = true;
                }
            }
        }
        closedir(d);
    }
    if (out_total)       *out_total       = total;
    if (out_unread)      *out_unread      = unread;
    if (out_fav)         *out_fav         = fav;
    if (out_has_subdirs) *out_has_subdirs = has_subdirs;
}

static int lib_item_status_rank(const lib_item_t *it) {
    // 0: 文件夹; 1: 在读中; 2: 未读; 3: 已读完; 4: 内置上手手札
    // 0: folders; 1: reading; 2: unread; 3: finished; 4: built-in guide
    if (it->is_dir) return 0;
    if (it->is_builtin) return 4;
    if (it->has_progress && it->progress_pct >= 100) return 3;
    if (it->has_progress) return 1;
    return 2;
}

static int cmp_lib_items(const void *a, const void *b) {
    const lib_item_t *ia = (const lib_item_t *)a;
    const lib_item_t *ib = (const lib_item_t *)b;
    // 文件夹始终置前；内置手札在非纯书名排序下置于末尾。
    // Folders always come first; built-in guide stays at the tail unless sorting purely by title.
    if (ia->is_dir != ib->is_dir) return ia->is_dir ? -1 : 1;
    if (ia->is_dir && ib->is_dir) return strcasecmp(ia->display, ib->display);

    uint8_t mode = s_app_ptr ? (uint8_t)(s_app.cfg.lib_sort_mode % PP_LIB_SORT_COUNT) : PP_LIB_SORT_STATUS;
    if (mode != PP_LIB_SORT_TITLE && ia->is_builtin != ib->is_builtin) {
        return ia->is_builtin ? 1 : -1;
    }

    if (mode == PP_LIB_SORT_RECENT) {
        bool ha = ia->updated_at[0] != '\0';
        bool hb = ib->updated_at[0] != '\0';
        if (ha != hb) return ha ? -1 : 1;
        if (ha && hb) {
            int c = strcmp(ib->updated_at, ia->updated_at); // 倒序：最近阅读在前 / Newest first
            if (c != 0) return c;
        }
        if (ia->progress_pct != ib->progress_pct) return (int)ib->progress_pct - (int)ia->progress_pct;
        return strcasecmp(ia->display, ib->display);
    }
    if (mode == PP_LIB_SORT_PROGRESS) {
        if (ia->has_progress != ib->has_progress) return ia->has_progress ? -1 : 1;
        if (ia->progress_pct != ib->progress_pct) return (int)ib->progress_pct - (int)ia->progress_pct;
        return strcasecmp(ia->display, ib->display);
    }
    if (mode == PP_LIB_SORT_ADDED) {
        if (ia->mtime_sec != ib->mtime_sec) return (ib->mtime_sec > ia->mtime_sec) ? 1 : -1;
        return strcasecmp(ia->display, ib->display);
    }
    if (mode == PP_LIB_SORT_TITLE) {
        return strcasecmp(ia->display, ib->display);
    }

    int ra = lib_item_status_rank(ia);
    int rb = lib_item_status_rank(ib);
    if (ra != rb) return ra - rb;
    return strcasecmp(ia->display, ib->display);
}

static bool lib_item_matches_filter(const lib_item_t *it) {
    if (!it) return false;
    if (s_app.lib_filter_favorite) {
        if (it->is_dir) return it->has_subdirs || (it->sub_fav_count > 0U);
        return it->is_favorite;
    }
    if (!s_app.lib_filter_unread) return true;
    if (it->is_dir) return it->has_subdirs || (it->sub_unread_count > 0U);
    return !it->has_progress;
}

static void rebuild_library_view(void) {
    s_app.lib_view_count = 0;
    for (int i = 0; i < s_app.lib_count && s_app.lib_view_count < MAX_LIB_ITEMS; ++i) {
        if (lib_item_matches_filter(&s_app.lib_items[i])) {
            s_app.lib_view_idx[s_app.lib_view_count++] = (uint16_t)i;
        }
    }
    int total_focusable = s_app.lib_view_count + (s_app.has_resume_card ? 1 : 0);
    if (total_focusable <= 0 || s_app.lib_focus_idx >= total_focusable) {
        s_app.lib_focus_idx = 0;
    }
    if (s_app.lib_focus_idx < 0) s_app.lib_focus_idx = 0;
}

static void scan_library_dir(void) {
    s_app.lib_count     = 0;
    s_app.empty_sd_card = false;
    s_app.has_resume_card = (s_app.cur_rel_dir[0] == '\0') &&
                            pp_store_load_last_session(&s_app.resume_anchor);

    // 一次性批量读入 ORD-1 进度摘要与收藏指纹列表至 PSRAM，避免开机逐本解压电子书与反复开关文件。
    // Batch-load ORD-1 progress summaries and favorites once into RAM to avoid per-book I/O at boot.
    pp_book_record_t *prog_recs = (pp_book_record_t *)hal_psram_alloc(sizeof(pp_book_record_t) * PP_MAX_BOOK_RECORDS);
    int prog_cnt = prog_recs ? pp_store_load_progress_summaries(prog_recs, PP_MAX_BOOK_RECORDS) : 0;
    uint32_t fav_crcs[PP_MAX_BOOK_RECORDS];
    int fav_cnt = pp_store_load_favorites(fav_crcs, PP_MAX_BOOK_RECORDS);
    s_app.lib_fav_count = fav_cnt;
    if (fav_cnt > 0) {
        memcpy(s_app.lib_fav_crcs, fav_crcs, (size_t)fav_cnt * sizeof(uint32_t));
    }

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
        if (!d && s_app.cur_rel_dir[0] != '\0') {
            // 当前子目录在传书或拔卡期间被删除/改名时，自动安全回退至 /Books 根目录。
            // Fall back cleanly to /Books root if the active subfolder was deleted or renamed externally.
            s_app.cur_rel_dir[0]  = '\0';
            s_app.lib_page        = 0;
            s_app.lib_focus_idx   = 0;
            s_app.has_resume_card = pp_store_load_last_session(&s_app.resume_anchor);
            snprintf(dir_path, sizeof(dir_path), "%s/Books", hal_sdcard_root());
            d = opendir(dir_path);
        }
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL && s_app.lib_count < MAX_LIB_ITEMS - 1) {
                if (ent->d_name[0] == '.') continue;
                char full[PP_MAX_PATH];
                int n_full = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
                if (n_full < 0 || (size_t)n_full >= sizeof(full)) continue;
                struct stat st;
                if (stat(full, &st) != 0) continue;

                bool is_dir = S_ISDIR(st.st_mode);
                if (!is_dir && !is_book_file(ent->d_name)) continue;

                lib_item_t *it = &s_app.lib_items[s_app.lib_count++];
                memset(it, 0, sizeof(*it));
                strncpy(it->name, ent->d_name, sizeof(it->name) - 1);
                if (is_dir) {
                    strncpy(it->display, ent->d_name, sizeof(it->display) - 1);
                } else {
                    pp_book_clean_filename_title(ent->d_name, it->display, sizeof(it->display));
                }
                strncpy(it->full_path, full, sizeof(it->full_path) - 1);
                it->is_dir    = is_dir;
                it->mtime_sec = (int64_t)st.st_mtime;

                if (is_dir) {
                    char sub_rel[PP_MAX_PATH];
                    if (s_app.cur_rel_dir[0]) {
                        snprintf(sub_rel, sizeof(sub_rel), "%s/%s", s_app.cur_rel_dir, ent->d_name);
                    } else {
                        snprintf(sub_rel, sizeof(sub_rel), "%s", ent->d_name);
                    }
                    inspect_folder_books(full, sub_rel, prog_recs, prog_cnt,
                                         fav_crcs, fav_cnt, s_app.lib_filter_favorite,
                                         &it->sub_count, &it->sub_unread_count,
                                         &it->sub_fav_count, &it->has_subdirs);
                    it->meta_loaded = true;
                } else {
                    pp_book_format_t bfmt = pp_book_detect_format(ent->d_name);
                    strncpy(it->fmt_code, pp_book_format_code(bfmt), sizeof(it->fmt_code) - 1);

                    // 在内存中通过相对路径秒级匹配阅读进度（书名始终保留干净文件名）。
                    // Match cached reading progress in RAM by relative path while keeping clean filename title.
                    char rel[PP_MAX_PATH];
                    if (s_app.cur_rel_dir[0]) {
                        snprintf(rel, sizeof(rel), "Books/%s/%s", s_app.cur_rel_dir, ent->d_name);
                    } else {
                        snprintf(rel, sizeof(rel), "Books/%s", ent->d_name);
                    }
                    for (int k = 0; k < prog_cnt; ++k) {
                        if (strcmp(prog_recs[k].rel_path, rel) == 0) {
                            it->crc32        = prog_recs[k].book_crc32;
                            it->progress_pct = prog_recs[k].progress_pct;
                            it->read_min     = prog_recs[k].total_read_sec / 60U;
                            it->has_progress = (prog_recs[k].progress_pct > 0 || prog_recs[k].total_read_sec > 0);
                            strncpy(it->updated_at, prog_recs[k].updated_at, sizeof(it->updated_at) - 1);
                            break;
                        }
                    }
                    // 仅对已有 progress.tsv 缓存指纹的书籍立即匹配收藏，其余延后至可见页或收藏筛选时再算 CRC32。
                    // Match favorites immediately when CRC32 is already known from progress.tsv; defer disk hashing otherwise.
                    if (fav_cnt > 0 && it->crc32 != 0U) {
                        for (int k = 0; k < fav_cnt; ++k) {
                            if (fav_crcs[k] == it->crc32) {
                                it->is_favorite = true;
                                break;
                            }
                        }
                    }
                }
            }
            closedir(d);
        }
        if (s_app.cur_rel_dir[0] == '\0' && s_app.lib_count == 0) {
            s_app.empty_sd_card = true;
        }
    }

    // 在根目录始终附上内置 LittleFS《墨简·上手手札.epub》（无卡/空卡即开即玩）。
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
            it->is_builtin  = true;
            it->meta_loaded = true;
            strncpy(it->fmt_code, "EPUB", sizeof(it->fmt_code) - 1);
            it->crc32       = pp_store_book_crc32(guide_path);
            for (int k = 0; k < fav_cnt; ++k) {
                if (fav_crcs[k] == it->crc32) {
                    it->is_favorite = true;
                    break;
                }
            }
            pp_reading_anchor_t anc;
            if (pp_store_load_progress(it->crc32, &anc)) {
                it->has_progress = (anc.progress_pct > 0 || anc.total_read_sec > 0);
                it->progress_pct = anc.progress_pct;
                it->read_min     = anc.total_read_sec / 60U;
            }
        }
    }

    if (prog_recs) hal_psram_free(prog_recs);

    if (s_app.lib_count > 1) {
        qsort(s_app.lib_items, (size_t)s_app.lib_count, sizeof(lib_item_t), cmp_lib_items);
    }
    rebuild_library_view();
}

// 仅在渲染书架当前页可见条目时按需补齐兼容进度（不再逐本拆包 EPUB 读元数据，兼顾速度与干净文件名）。
// 若补齐过程中发现旧版 .pos 进度导致已读态变化，返回 true 以便调用方立即重排与同步筛选视图。
// Lazily load legacy progress for visible bookshelf rows without opening EPUB archives;
// returns true if any item's read status changed so the caller can re-sort and re-filter immediately.
static bool ensure_visible_lib_metadata(int start_idx, int count) {
    if (s_app.safe_mode_active) return false;
    bool status_changed = false;
    int end_idx = start_idx + count;
    if (end_idx > s_app.lib_view_count) end_idx = s_app.lib_view_count;
    for (int i = start_idx; i < end_idx; ++i) {
        lib_item_t *it = &s_app.lib_items[s_app.lib_view_idx[i]];
        if (it->is_dir || it->is_builtin || it->meta_loaded) continue;
        it->meta_loaded = true;

        if (!it->has_progress || (s_app.lib_fav_count > 0 && !it->is_favorite)) {
            if (it->crc32 == 0U) it->crc32 = pp_store_book_crc32(it->full_path);
        }
        if (s_app.lib_fav_count > 0 && it->crc32 != 0U && !it->is_favorite) {
            for (int k = 0; k < s_app.lib_fav_count; ++k) {
                if (s_app.lib_fav_crcs[k] == it->crc32) {
                    it->is_favorite = true;
                    if (s_app.lib_filter_favorite) status_changed = true;
                    break;
                }
            }
        }
        if (!it->has_progress) {
            pp_reading_anchor_t anc;
            if (pp_store_load_progress_by_path(it->full_path, it->crc32, &anc)) {
                bool now_has = (anc.progress_pct > 0 || anc.total_read_sec > 0);
                it->has_progress = now_has;
                it->progress_pct = anc.progress_pct;
                it->read_min     = anc.total_read_sec / 60U;
                if (now_has) status_changed = true;
            }
        }
    }
    return status_changed;
}

static void invalidate_book_excerpt_cache(void) {
    s_app.book_excerpt_cache_valid = false;
    s_app.book_excerpt_cache_crc   = 0;
    s_app.book_excerpt_count       = 0;
}

static void sync_page_excerpt_underlines(void) {
    memset(s_app.underline_mask, 0, sizeof(s_app.underline_mask));
    if (!s_app.doc || s_app.cur_page.glyph_count == 0) return;

    pp_reading_anchor_t cur_anc;
    pp_book_fill_anchor(s_app.doc, &cur_anc);
    // 按书 CRC32 常驻内存缓存本书摘录列表，翻页 0 次 SD 读盘，仅开书或增删摘录时刷新。
    // Cache current book's excerpts in RAM by CRC32 so page turns do zero excerpts.jsonl disk I/O.
    if (!s_app.book_excerpt_cache_valid || s_app.book_excerpt_cache_crc != cur_anc.book_crc32) {
        s_app.book_excerpt_count = pp_store_load_excerpts(cur_anc.book_crc32,
                                                          s_app.book_excerpt_cache,
                                                          PP_MAX_PAGE_EXCERPTS);
        s_app.book_excerpt_cache_crc   = cur_anc.book_crc32;
        s_app.book_excerpt_cache_valid = true;
    }
    if (s_app.book_excerpt_count <= 0) return;

    // 拼接当前页连续 UTF-8 字符串及每个字节对应的字形下标，精准回显跨行/跨格式句子下划线。
    // Flatten current page glyphs into UTF-8 + byte-to-glyph table to mark saved excerpt underlines.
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

    const pp_book_format_t bfmt = pp_book_format(s_app.doc);
    const bool is_stream_fmt = (bfmt == PP_FMT_TXT || bfmt == PP_FMT_MD ||
                                bfmt == PP_FMT_HTML || bfmt == PP_FMT_RTF);

    for (int ei = 0; ei < s_app.book_excerpt_count; ++ei) {
        const pp_excerpt_t *ex = &s_app.book_excerpt_cache[ei];
        if (!is_stream_fmt && ex->spine_index != cur_anc.spine_index) continue;
        const char *needle = ex->text;
        if (!needle[0]) continue;
        size_t cl = 0;
        for (size_t k = 0; needle[k] && cl + 1 < sizeof(s_app.scratch_clean_needle); ++k) {
            if (needle[k] != '\n' && needle[k] != '\r') clean_n[cl++] = needle[k];
        }
        clean_n[cl] = '\0';
        if (cl < 3) continue;

        bool matched_full = false;
        const char *search_from = page_utf8;
        const char *hit = NULL;
        while ((hit = strstr(search_from, clean_n)) != NULL) {
            matched_full = true;
            size_t b_start = (size_t)(hit - page_utf8);
            size_t b_end   = b_start + cl;
            if (b_end > pos) b_end = pos;
            for (size_t b = b_start; b < b_end; ++b) {
                s_app.underline_mask[byte_to_glyph[b]] = 1U;
            }
            search_from = hit + cl;
        }

        // 跨页长句摘录回显：匹配页尾与摘录前缀、或页首与摘录后缀（至少 9 字节 / 3 个汉字以防误匹配）。
        // Cross-page excerpt underline: match page suffix vs excerpt prefix, or page prefix vs excerpt suffix (>=9B).
        if (!matched_full && cl >= 9U && pos >= 9U) {
            size_t max_ov = (cl - 1U < pos) ? (cl - 1U) : pos;
            for (size_t ov = max_ov; ov >= 9U; --ov) {
                if (((uint8_t)page_utf8[pos - ov] & 0xC0U) == 0x80U) continue;
                if (((uint8_t)clean_n[ov] & 0xC0U) == 0x80U) continue;
                if (memcmp(page_utf8 + pos - ov, clean_n, ov) == 0) {
                    for (size_t b = pos - ov; b < pos; ++b) {
                        s_app.underline_mask[byte_to_glyph[b]] = 1U;
                    }
                    break;
                }
            }
            for (size_t ov = max_ov; ov >= 9U; --ov) {
                if (((uint8_t)clean_n[cl - ov] & 0xC0U) == 0x80U) continue;
                if (((uint8_t)page_utf8[ov] & 0xC0U) == 0x80U) continue;
                if (memcmp(page_utf8, clean_n + cl - ov, ov) == 0) {
                    for (size_t b = 0; b < ov; ++b) {
                        s_app.underline_mask[byte_to_glyph[b]] = 1U;
                    }
                    break;
                }
            }
        }
    }
}

static void track_reading_activity_delta(uint32_t add_pages) {
    uint64_t now = hal_uptime_ms();
    if (s_app.doc && s_app.view == PP_VIEW_READER && s_app.read_tick_ms > 0 && now > s_app.read_tick_ms) {
        uint64_t dt = now - s_app.read_tick_ms;
        // 仅统计 <= 180 秒的真实活跃阅读间隔，静置忘关屏不虚增时长。
        // Count only active intervals <= 180s to avoid inflating idle reading time.
        if (dt <= 180000ULL) {
            s_app.unsaved_read_ms += dt;
        }
    }
    s_app.unsaved_pages += add_pages;
    if (s_app.view == PP_VIEW_READER) {
        s_app.read_tick_ms = now;
    }
}

static void pause_reader_view_timing(void) {
    if (s_app.view == PP_VIEW_READER) {
        track_reading_activity_delta(0);
    }
    s_app.read_tick_ms = 0;
}

static void resume_reader_view_timing(void) {
    s_app.read_tick_ms = hal_uptime_ms();
}

static epd_refresh_mode_t reader_restore_refresh_mode(void) {
    if (s_app.cur_page.has_grayscale_img ||
        (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ)) {
        return EPD_REFRESH_FULL_GC16;
    }
    return EPD_REFRESH_FAST_DU;
}

static void flush_reading_stats(bool new_session) {
    if (!s_app.doc) return;
    track_reading_activity_delta(0);
    uint32_t add_sec = (uint32_t)(s_app.unsaved_read_ms / 1000ULL);
    uint32_t add_pg  = s_app.unsaved_pages;
    if (add_sec > 0 || add_pg > 0 || new_session) {
        s_app.unsaved_read_ms %= 1000ULL;
        s_app.unsaved_pages = 0;
        refresh_pmu_snapshot_ex(false);
        pp_reading_anchor_t anc;
        pp_book_fill_anchor(s_app.doc, &anc);
        if (s_app.book_stats_seeded) {
            anc.total_read_sec = s_app.book_total_read_sec;
            anc.read_sessions  = s_app.book_read_sessions;
        }
        (void)pp_store_record_reading_activity(&anc, add_sec, add_pg, new_session, &s_app.pmu);
        s_app.book_total_read_sec += add_sec;
        if (new_session) {
            s_app.book_read_sessions = s_app.book_read_sessions ? (s_app.book_read_sessions + 1U) : 1U;
        }
        s_app.book_stats_seeded = true;
    }
}

static void save_active_book_progress_ex(bool new_session) {
    if (!s_app.doc) return;
    track_reading_activity_delta(0);
    uint32_t add_sec = (uint32_t)(s_app.unsaved_read_ms / 1000ULL);
    uint32_t add_pg  = s_app.unsaved_pages;
    if (add_sec > 0 || add_pg > 0 || new_session) {
        s_app.unsaved_read_ms %= 1000ULL;
        s_app.unsaved_pages = 0;
        refresh_pmu_snapshot_ex(false);
    }
    pp_reading_anchor_t anc;
    pp_book_fill_anchor(s_app.doc, &anc);
    if (s_app.book_stats_seeded) {
        anc.total_read_sec = s_app.book_total_read_sec;
        anc.read_sessions  = s_app.book_read_sessions;
    }
    (void)pp_store_save_progress_and_activity(&anc, add_sec, add_pg, new_session, &s_app.pmu);
    s_app.book_total_read_sec  += add_sec;
    if (new_session) {
        s_app.book_read_sessions = s_app.book_read_sessions ? (s_app.book_read_sessions + 1U) : 1U;
    }
    s_app.book_stats_seeded     = true;
    s_app.progress_dirty        = false;
    s_app.progress_dirty_flips  = 0;
}

static void save_active_book_progress(void) {
    save_active_book_progress_ex(false);
}

static void flush_pending_progress_if_dirty(void) {
    if (s_app.doc && s_app.progress_dirty) {
        save_active_book_progress();
    }
}

static void close_active_book_clean(void) {
    if (!s_app.doc) return;
    save_active_book_progress();
    pp_book_close(s_app.doc);
    s_app.doc = NULL;
    s_app.book_stats_seeded    = false;
    s_app.prefetch_pending     = false;
    s_app.settings_return_view = PP_VIEW_LIBRARY;
    invalidate_book_excerpt_cache();
}

static bool open_book_at_path_ex(const char *path, bool use_saved_progress, bool defer_session_save) {
    if (!path || !path[0]) return false;

    // 拷贝路径并先释放旧书句柄与 PSRAM，杜绝同时驻留两本 pp_book_doc_t 导致 8MB PSRAM 耗尽。
    // Copy path and release the previous book before opening the next so two docs never coexist in PSRAM.
    char target_path[PP_MAX_PATH];
    snprintf(target_path, sizeof(target_path), "%s", path);
    uint32_t prev_book_crc = 0U;
    if (s_app.doc) {
        pp_reading_anchor_t prev_anc;
        pp_book_fill_anchor(s_app.doc, &prev_anc);
        prev_book_crc = prev_anc.book_crc32;
    }
    close_active_book_clean();

    hal_boot_set_opening_flag(true);
    s_app.opening_guard_active   = true;
    s_app.opening_guard_clear_ms = hal_uptime_ms() + 2000ULL;

    pp_reading_anchor_t saved;
    memset(&saved, 0, sizeof(saved));
    uint32_t crc = pp_store_book_crc32(target_path);
    if (crc != prev_book_crc) {
        s_app.search_query[0]  = '\0';
        s_app.search_hit_count = 0;
        s_app.search_hit_page  = 0;
        s_app.search_focus_idx = 0;
    }
    bool has_saved = pp_store_load_progress_by_path(target_path, crc, &saved);
    const pp_reading_anchor_t *resume_ptr = (use_saved_progress && has_saved) ? &saved : NULL;

    pp_book_doc_t *ndoc = pp_book_open(target_path, &s_app.cfg, resume_ptr);
    if (!ndoc) {
        hal_boot_set_opening_flag(false);
        s_app.opening_guard_active = false;
        show_toast("无法打开该书籍，请检查文件格式", 2400ULL);
        return false;
    }

    s_app.doc                   = ndoc;
    s_app.toast_msg[0]          = '\0';
    s_app.jump_undo.valid       = false;
    s_app.flips_since_gc16      = 0;
    s_app.read_tick_ms          = hal_uptime_ms();
    s_app.unsaved_read_ms       = 0;
    s_app.unsaved_pages         = 0;
    s_app.progress_dirty        = false;
    s_app.progress_dirty_flips  = 0;
    // 即使跳过位置恢复（如跨书直跳摘录），也必须继承历史累计时长与场次，避免归零覆盖。
    // Always inherit existing total_read_sec and read_sessions even when skipping position resume.
    s_app.book_total_read_sec   = has_saved ? saved.total_read_sec : 0U;
    s_app.book_read_sessions    = has_saved ? saved.read_sessions : 0U;
    s_app.book_stats_seeded     = has_saved;
    s_app.prefetch_pending      = true;
    invalidate_book_excerpt_cache();

    (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                 &s_app.cfg, &s_app.cur_page);
    sync_page_excerpt_underlines();
    if (!defer_session_save) {
        save_active_book_progress_ex(true);
    }

    if (!s_app.cfg.first_boot_done) {
        s_app.show_onboarding = true;
    }
    // 用户手动成功打开一本书后解除开机安全模式锁，使 /Fonts 与 /Dicts 在本次会话恢复可用。
    // Once the user manually opens a book cleanly, lift boot safe-mode lockout for fonts & dicts.
    if (s_app.safe_mode_active) {
        s_app.safe_mode_active = false;
        s_app.banner_msg[0]    = '\0';
    }
    s_app.view = PP_VIEW_READER;
    return true;
}

static bool open_book_at_path(const char *path, bool use_saved_progress) {
    return open_book_at_path_ex(path, use_saved_progress, false);
}

/* ---- 公共 UI 组件：矢量电量、顶栏、按钮、折行与底沿 4px 章节微刻度条 ---- */
/* ---- Shared UI Widgets: Vector Battery, Topbar, Buttons, Wrapped Text & Plato Bar ---- */

static int topbar_height(uint16_t canvas_h) {
    return (canvas_h < 800) ? 64 : 72;
}

// 在电池框内部居中绘制带反差描边的矢量闪电符号（不增加外部占位宽度，杜绝右上角 UI 重叠）。
// Draw a crisp vector lightning bolt centered inside the battery icon (zero extra width, no header overlap).
static void draw_battery_charging_bolt(pp_canvas_t *c, int ix, int iy, int icon_w, int icon_h) {
    // 10 行紧凑矢量闪电点阵（每行 x 偏移与像素宽，以中心 cx 居中）
    // Compact 10-row vector lightning bolt silhouette centered inside the battery body.
    static const struct { int8_t dx; uint8_t w; } k_bolt[10] = {
        {  0, 3 },
        { -1, 3 },
        { -2, 3 },
        { -3, 4 },
        { -4, 8 },
        { -3, 8 },
        {  0, 4 },
        {  0, 3 },
        { -1, 3 },
        { -2, 3 },
    };
    const int cx = ix + icon_w / 2;
    const int y0 = iy + (icon_h - 10) / 2;
    // 先绘 1px 纯白外廓，确保在 0% 空白底或 100% 满电黑底上均清晰锐利。
    // Paint 1px pure-white halo first so the bolt stays razor-sharp over both empty and 100%-filled bars.
    for (int r = 0; r < 10; ++r) {
        pp_canvas_fill_rect(c, cx + k_bolt[r].dx - 1, y0 + r - 1, (int)k_bolt[r].w + 2, 3, PP_GRAY_WHITE);
    }
    for (int r = 0; r < 10; ++r) {
        pp_canvas_fill_rect(c, cx + k_bolt[r].dx, y0 + r, (int)k_bolt[r].w, 1, PP_GRAY_BLACK);
    }
}

// 绘制零字体依赖的矢量电池图标与电量百分比，返回占用的总像素宽度。
// Draw a crisp pixel-aligned vector battery icon + percentage (zero missing-glyph risk); returns total width.
static int draw_status_battery(pp_canvas_t *c, int right_x, int y_top, uint8_t px_size) {
    uint8_t pct = s_app.pmu.battery_percent;
    if (pct > 100) pct = 100;
    bool critical_warn = (!s_app.pmu.is_charging && pct <= 10);

    char bat[24];
    if (critical_warn) {
        snprintf(bat, sizeof(bat), "!%u%%", (unsigned)pct);
    } else {
        // 充电态将闪电绘入电池内部，百分比不再加 "+" 前缀，宽度恒定不挤占顶栏右侧按钮！
        // Charging bolt sits inside the battery icon so the "%u%%" width stays constant with zero overlap!
        snprintf(bat, sizeof(bat), "%u%%", (unsigned)pct);
    }

    int icon_h = (px_size >= 26) ? 16 : 14;
    int icon_w = (px_size >= 26) ? 28 : 26;
    int nub_w  = 3;
    int nub_h  = icon_h - 6;
    int gap    = 5;
    int text_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, px_size, bat);

    if (critical_warn) {
        // 一级低电温和提醒：反色胶囊（不弹窗打断阅读）。
        // Level-1 <=10% gentle battery reminder: inverted pill without intrusive dialogs.
        int pad_x   = 8;
        int total_w = pad_x + icon_w + nub_w + gap + text_w + pad_x;
        int bx      = right_x - total_w;
        int ix      = bx + pad_x;
        int iy      = y_top + (px_size - icon_h) / 2;

        pp_canvas_fill_rect(c, bx, y_top - 3, total_w, px_size + 6, PP_GRAY_BLACK);
        pp_canvas_stroke_rect(c, ix, iy, icon_w, icon_h, 2, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, ix + icon_w, iy + (icon_h - nub_h) / 2, nub_w, nub_h, PP_GRAY_WHITE);
        if (pct > 0) {
            pp_canvas_fill_rect(c, ix + 3, iy + 3, 2, icon_h - 6, PP_GRAY_WHITE);
        }
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, px_size, 1, 3, PP_GRAY_WHITE,
                          ix + icon_w + nub_w + gap, y_top, text_w + 4, bat);
        return total_w;
    }

    int total_w = icon_w + nub_w + gap + text_w;
    int ix      = right_x - total_w;
    int iy      = y_top + (px_size - icon_h) / 2;

    pp_canvas_stroke_rect(c, ix, iy, icon_w, icon_h, 2, PP_GRAY_BLACK);
    pp_canvas_fill_rect(c, ix + icon_w, iy + (icon_h - nub_h) / 2, nub_w, nub_h, PP_GRAY_BLACK);
    int inner_max = icon_w - 6;
    int fill_w    = (inner_max * (int)pct + 50) / 100;
    if (pct > 0 && fill_w < 2) fill_w = 2;
    if (fill_w > inner_max) fill_w = inner_max;
    if (fill_w > 0) {
        pp_canvas_fill_rect(c, ix + 3, iy + 3, fill_w, icon_h - 6,
                            s_app.pmu.is_charging ? PP_GRAY_MID : PP_GRAY_BLACK);
    }
    if (s_app.pmu.is_charging) {
        draw_battery_charging_bolt(c, ix, iy, icon_w, icon_h);
    }
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, px_size, 0, 2, PP_GRAY_DARK,
                      ix + icon_w + nub_w + gap, y_top, text_w + 4, bat);
    return total_w;
}

// 在深色/摄影背景（壁纸、真实书封锁屏）右上角绘制带白底黑框衬底的电量胶囊，避免深色画面淹没电量图标。
// Draw battery status inside a crisp white-fill / black-border pill so it stays legible over dark wallpapers/covers.
static void draw_status_battery_pill(pp_canvas_t *c, int right_x, int y_top, uint8_t px_size) {
    uint8_t pct = s_app.pmu.battery_percent;
    if (pct > 100) pct = 100;
    bool critical_warn = (!s_app.pmu.is_charging && pct <= 10);
    if (critical_warn) {
        // 临界低电自身已带黑底白字反色胶囊，补 1px 白外框即可在黑底壁纸上清晰可见。
        // Critical pill is already inverted black-on-white; add 1px white outline via direct draw.
        int w = draw_status_battery(c, right_x, y_top, px_size);
        pp_canvas_stroke_rect(c, right_x - w - 1, y_top - 4, w + 2, px_size + 8, 1, PP_GRAY_WHITE);
        return;
    }
    char bat[24];
    snprintf(bat, sizeof(bat), "%u%%", (unsigned)pct);
    int icon_w = (px_size >= 26) ? 28 : 26;
    int text_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, px_size, bat);
    int inner_w = icon_w + 3 + 5 + text_w;
    int pad_x = 10, pad_y = 5;
    int px = right_x - inner_w - pad_x;
    int py = y_top - pad_y;
    int pw = inner_w + pad_x * 2;
    int ph = (int)px_size + pad_y * 2;
    pp_canvas_fill_rect(c, px, py, pw, ph, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, px, py, pw, ph, 1, PP_GRAY_BLACK);
    (void)draw_status_battery(c, right_x, y_top, px_size);
}

static void draw_topbar_ex(pp_canvas_t *c, const char *left_title, const char *right_info,
                           bool show_clock, int extra_right_reserve) {
    const int h = topbar_height(c->height);
    pp_canvas_fill_rect(c, 0, 0, c->width, h, PP_GRAY_WHITE);
    pp_canvas_fill_rect(c, 0, h - 2, c->width, 2, PP_GRAY_BLACK);

    int bat_w = draw_status_battery(c, c->width - 20, (h - PP_UI_PX_FOOTER) / 2, PP_UI_PX_FOOTER);
    int right_edge = c->width - 20 - bat_w;

    if (right_info && right_info[0]) {
        int rw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, right_info);
        int rx = right_edge - 16 - rw;
        if (rx > 180) {
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                              rx, (h - PP_UI_PX_FOOTER) / 2, rw + 6, right_info);
            right_edge = rx;
        }
    } else if (show_clock) {
        char clk[16];
        snprintf(clk, sizeof(clk), "%02u:%02u",
                 (unsigned)(s_app.pmu.hour % 24), (unsigned)(s_app.pmu.minute % 60));
        int cw_clk = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, clk);
        int rx = right_edge - 16 - cw_clk;
        if (rx > 180) {
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                              rx, (h - PP_UI_PX_FOOTER) / 2, cw_clk + 6, clk);
            right_edge = rx;
        }
    }

    int left_max_w = right_edge - extra_right_reserve - 32;
    if (left_max_w < 80) left_max_w = 80;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                      20, (h - PP_UI_PX_MD) / 2, left_max_w, left_title);
}

static void draw_topbar(pp_canvas_t *c, const char *left_title, const char *right_info) {
    draw_topbar_ex(c, left_title, right_info, true, 0);
}

static void draw_button_ex(pp_canvas_t *c, pp_rect_t r, const char *label,
                           uint8_t px_size, bool inverted, bool disabled) {
    uint8_t bg     = inverted ? PP_GRAY_BLACK : PP_GRAY_WHITE;
    uint8_t border = disabled ? PP_GRAY_LIGHT : PP_GRAY_BLACK;
    uint8_t fg     = inverted ? PP_GRAY_WHITE : (disabled ? PP_GRAY_MID : PP_GRAY_BLACK);
    pp_canvas_fill_rect(c, r.x, r.y, r.w, r.h, bg);
    pp_canvas_stroke_rect(c, r.x, r.y, r.w, r.h, disabled ? 1 : 2, border);
    int tw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, px_size, label);
    int max_tw = r.w - 12;
    if (max_tw < 8) max_tw = 8;
    int tx = r.x + (r.w - (tw < max_tw ? tw : max_tw)) / 2;
    int ty = r.y + (r.h - (int)px_size) / 2;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, px_size, inverted ? 1 : 0,
                      inverted ? 3 : 2, fg, tx, ty, max_tw, label);
}

static void draw_button(pp_canvas_t *c, pp_rect_t r, const char *label, bool inverted) {
    draw_button_ex(c, r, label, PP_UI_PX_BADGE, inverted, false);
}

// 按像素宽度截断 UTF-8 文本并保留省略号，确保按钮/列表的固定前后缀永不被长字体名挤出画面。
// Fit a UTF-8 label within max_px (appending "…" on overflow) so surrounding prefix/suffix never clip.
static void fit_utf8_with_ellipsis(pp_font_role_t role, uint8_t px_size,
                                   const char *src, int max_px,
                                   char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return;
    dst[0] = '\0';
    if (!src || !*src || max_px <= 0) return;

    if (pp_font_measure_utf8(role, px_size, src) <= max_px) {
        size_t slen = strlen(src);
        if (slen >= dst_cap) slen = dst_cap - 1U;
        memcpy(dst, src, slen);
        dst[slen] = '\0';
        return;
    }

    static const char k_ell[] = "\xE2\x80\xA6"; // "…" (U+2026)
    const size_t ell_len = sizeof(k_ell) - 1U;
    const int ell_w = pp_font_measure_advance(role, px_size, 0x2026U);
    if (ell_w > max_px || ell_len >= dst_cap) return;

    int cur_w = 0;
    size_t out = 0;
    const char *p = src;
    while (*p) {
        const char *prev = p;
        uint32_t cp = pp_utf8_next(&p);
        if (!cp) break;
        size_t clen = (size_t)(p - prev);
        int adv = pp_font_measure_advance(role, px_size, cp);
        if (cur_w + adv + ell_w > max_px) break;
        if (out + clen + ell_len >= dst_cap) break;
        memcpy(dst + out, prev, clen);
        out += clen;
        cur_w += adv;
    }
    memcpy(dst + out, k_ell, ell_len);
    dst[out + ell_len] = '\0';
}

static bool rect_contains(pp_rect_t r, int x, int y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// 折行绘制多行 UI 段落并返回下一行起始 Y 坐标，确保长文本绝不横向截断。
// Draw wrapped multi-line UI paragraph and return next baseline Y to prevent horizontal clipping.
static int draw_wrapped_ui_paragraph_ex(pp_canvas_t *c, pp_font_role_t role, uint8_t fsize,
                                        uint8_t weight, uint8_t contrast, uint8_t color,
                                        int x, int y, int max_w, int max_h, int line_h,
                                        const char *utf8) {
    const char *p = utf8;
    int cur_y = y;
    while (*p && cur_y + (int)fsize <= y + max_h) {
        char line_buf[256];
        size_t bpos = 0;
        int w = 0;
        while (*p) {
            const char *prev = p;
            uint32_t cp = pp_utf8_next(&p);
            if (!cp || cp == '\n') break;
            int adv = pp_font_measure_advance(role, fsize, cp);
            if (w + adv > max_w && bpos > 0) {
                // 简易行首禁则：避免句逗闭引号孤悬在下一行首 / Avoid orphan closing punctuation at line start
                if (pp_cjk_is_line_start_forbidden(cp) && w + adv <= max_w + (int)fsize / 2) {
                    size_t clen = (size_t)(p - prev);
                    if (bpos + clen < sizeof(line_buf)) {
                        memcpy(line_buf + bpos, prev, clen);
                        bpos += clen;
                    }
                    break;
                }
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
        pp_font_draw_utf8(c, role, fsize, weight, contrast, color, x, cur_y, max_w, line_buf);
        cur_y += line_h;
    }
    return cur_y;
}

static void draw_wrapped_ui_paragraph(pp_canvas_t *c, pp_font_role_t role, uint8_t fsize,
                                      int x, int y, int max_w, int max_h, int line_h,
                                      const char *utf8) {
    (void)draw_wrapped_ui_paragraph_ex(c, role, fsize, 0, 2, PP_GRAY_BLACK,
                                       x, y, max_w, max_h, line_h, utf8);
}

static void draw_toast_banner(pp_canvas_t *c, int y_top) {
    if (!s_app.toast_msg[0]) return;
    int tw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, s_app.toast_msg) + 32;
    if (tw > c->width - 32) tw = c->width - 32;
    int tx = (c->width - tw) / 2;
    pp_canvas_fill_rect(c, tx, y_top, tw, 40, PP_GRAY_BLACK);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                      tx + 16, y_top + 8, tw - 24, s_app.toast_msg);
}

/* ---- 共享布局几何计算器（绘制与触控命中 100% 同源，杜绝偏移） ---- */
/* ---- Shared Layout Geometry Helpers (100% Identical Render & Hitboxes) ---- */

typedef struct {
    int       top_h;
    int       footer_h;
    int       footer_y;
    int       cur_y;
    int       resume_y;
    int       resume_h;
    int       empty_y;
    int       empty_h;
    int       list_y;
    int       per_page;
    int       row_h;
    pp_rect_t btn_filter;
    pp_rect_t btn_stats;
    pp_rect_t btn_settings;
    pp_rect_t btn_prev_page;
    pp_rect_t btn_sort;
    pp_rect_t btn_fav;
    pp_rect_t btn_next_page;
} lib_layout_t;

static void compute_library_layout(uint16_t cw, uint16_t ch, lib_layout_t *L) {
    memset(L, 0, sizeof(*L));
    bool landscape = (ch < 800);
    L->top_h    = topbar_height(ch);
    L->footer_h = landscape ? 72 : 84;
    L->footer_y = ch - L->footer_h;

    // 顶栏右侧为电量留足 144px（100% 满电/充电闪电/低电反色胶囊均零重叠），左侧依次排布 [仅未读]、[阅读记录]、[设置]。
    // Reserve 144px on top-right for battery, placing [仅未读], [阅读记录] & [设置] cleanly to its left.
    const int btn_h = landscape ? 42 : 46;
    const int btn_y = (L->top_h - btn_h) / 2;
    const int bat_reserve = 144;
    L->btn_settings = (pp_rect_t){ (int16_t)(cw - bat_reserve - 88), (int16_t)btn_y, 88, (int16_t)btn_h };
    int right_anchor_x = L->btn_settings.x;
    if (!s_app.cur_rel_dir[0]) {
        L->btn_stats = (pp_rect_t){ (int16_t)(L->btn_settings.x - 10 - 136), (int16_t)btn_y, 136, (int16_t)btn_h };
        right_anchor_x = L->btn_stats.x;
    } else {
        L->btn_stats = (pp_rect_t){ 0, 0, 0, 0 };
    }
    if (!s_app.empty_sd_card) {
        L->btn_filter = (pp_rect_t){ (int16_t)(right_anchor_x - 10 - 104), (int16_t)btn_y, 104, (int16_t)btn_h };
    } else {
        L->btn_filter = (pp_rect_t){ 0, 0, 0, 0 };
    }

    int py = L->footer_y + 12;
    int ph = L->footer_h - 24;
    if (landscape) {
        L->btn_prev_page = (pp_rect_t){ 20, (int16_t)py, 152, (int16_t)ph };
        L->btn_sort      = (pp_rect_t){ 184, (int16_t)py, 152, (int16_t)ph };
        L->btn_next_page = (pp_rect_t){ (int16_t)(cw - 20 - 152), (int16_t)py, 152, (int16_t)ph };
        L->btn_fav       = (pp_rect_t){ (int16_t)(L->btn_next_page.x - 12 - 152), (int16_t)py, 152, (int16_t)ph };
    } else {
        L->btn_prev_page = (pp_rect_t){ 16, (int16_t)py, 124, (int16_t)ph };
        L->btn_sort      = (pp_rect_t){ 148, (int16_t)py, 122, (int16_t)ph };
        L->btn_next_page = (pp_rect_t){ (int16_t)(cw - 16 - 124), (int16_t)py, 124, (int16_t)ph };
        L->btn_fav       = (pp_rect_t){ (int16_t)(L->btn_next_page.x - 8 - 122), (int16_t)py, 122, (int16_t)ph };
    }

    int y = L->top_h + 6;
    if (s_app.banner_msg[0]) {
        y += 58;
    }
    if (s_app.has_resume_card) {
        L->resume_y = y;
        L->resume_h = landscape ? 156 : 180;
        y += L->resume_h + 14;
    }
    if (s_app.empty_sd_card) {
        L->empty_y = y;
        L->empty_h = 84;
        y += L->empty_h + 22;
    }
    L->list_y = y;

    int avail_h = L->footer_y - L->list_y;
    int max_rows = landscape ? (s_app.has_resume_card ? 3 : 4) : (s_app.has_resume_card ? 6 : 8);
    int fit_rows = avail_h / PP_LIST_ROW_MIN_H;
    int per_page = (fit_rows > 0 && fit_rows < max_rows) ? fit_rows : max_rows;
    if (per_page < 1) per_page = 1;
    L->per_page = per_page;
    L->row_h    = (avail_h > 0) ? (avail_h / per_page) : PP_LIST_ROW_MIN_H;
}

typedef struct {
    int       py;
    int       ph;
    pp_rect_t btn_stay;
    pp_rect_t btn_library;
} book_finished_layout_t;

static void compute_book_finished_layout(uint16_t cw, uint16_t ch, book_finished_layout_t *F) {
    memset(F, 0, sizeof(*F));
    bool landscape = (ch < 800);
    F->ph = landscape ? 248 : 300;
    F->py = ch - F->ph;
    int btn_h = landscape ? 64 : 76;
    int btn_y = ch - btn_h - (landscape ? 24 : 36);
    int gap   = 20;
    int bw    = (cw - 48 - gap) / 2;
    F->btn_stay    = (pp_rect_t){ 24, (int16_t)btn_y, (int16_t)bw, (int16_t)btn_h };
    F->btn_library = (pp_rect_t){ (int16_t)(24 + bw + gap), (int16_t)btn_y, (int16_t)bw, (int16_t)btn_h };
}

typedef struct {
    int       top_h;
    int       footer_h;
    int       footer_y;
    int       row_h;
    pp_rect_t btn_page_tab;
    pp_rect_t row0_wifi;
    pp_rect_t row0_usb;
    pp_rect_t row5_guide;
    pp_rect_t row5_ota;
    pp_rect_t btn_credits;
} settings_layout_t;

static void compute_settings_layout(uint16_t cw, uint16_t ch, settings_layout_t *S) {
    memset(S, 0, sizeof(*S));
    bool landscape = (ch < 800);
    S->top_h    = topbar_height(ch);
    S->footer_h = landscape ? 56 : 64;
    S->footer_y = ch - S->footer_h;
    S->row_h    = (S->footer_y - S->top_h) / 6;

    // 顶栏右侧留出 144px 给电量，左侧放置 [进阶 2/2] / [基础 1/2] 切页胶囊（不改变任何行坐标）。
    // Top-bar page switch pill left of the 144px battery zone without shifting row geometry.
    const int tab_h = landscape ? 42 : 46;
    const int tab_y = (S->top_h - tab_h) / 2;
    S->btn_page_tab = (pp_rect_t){ (int16_t)(cw - 144 - 146), (int16_t)tab_y, 146, (int16_t)tab_h };

    int cbw = 136;
    int cbh = landscape ? 42 : 46;
    S->btn_credits = (pp_rect_t){
        (int16_t)(cw - 20 - cbw),
        (int16_t)(S->footer_y + (S->footer_h - cbh) / 2),
        (int16_t)cbw,
        (int16_t)cbh,
    };

    if (landscape) {
        int bw = 248;
        int bh = S->row_h - 30;
        if (bh < 44) bh = 44;
        int x_r = cw - 32 - bw;
        int x_l = x_r - 16 - bw;
        int y0  = S->top_h + (S->row_h - bh) / 2;
        int y5  = S->top_h + 5 * S->row_h + (S->row_h - bh) / 2;
        S->row0_wifi  = (pp_rect_t){ (int16_t)x_l, (int16_t)y0, (int16_t)bw, (int16_t)bh };
        S->row0_usb   = (pp_rect_t){ (int16_t)x_r, (int16_t)y0, (int16_t)bw, (int16_t)bh };
        S->row5_guide = (pp_rect_t){ (int16_t)x_l, (int16_t)y5, (int16_t)bw, (int16_t)bh };
        S->row5_ota   = (pp_rect_t){ (int16_t)x_r, (int16_t)y5, (int16_t)bw, (int16_t)bh };
    } else {
        int bw = (cw - 64 - 16) / 2;
        int bh = 68;
        int y0 = S->top_h + S->row_h - bh - 22;
        int y5 = S->top_h + 5 * S->row_h + S->row_h - bh - 22;
        S->row0_wifi  = (pp_rect_t){ 32, (int16_t)y0, (int16_t)bw, (int16_t)bh };
        S->row0_usb   = (pp_rect_t){ (int16_t)(32 + bw + 16), (int16_t)y0, (int16_t)bw, (int16_t)bh };
        S->row5_guide = (pp_rect_t){ 32, (int16_t)y5, (int16_t)bw, (int16_t)bh };
        S->row5_ota   = (pp_rect_t){ (int16_t)(32 + bw + 16), (int16_t)y5, (int16_t)bw, (int16_t)bh };
    }
}

typedef struct {
    int       mh;
    int       my;
    int       header_h;
    int       undo_y;
    int       undo_h;
    int       row_y[4];
    int       row_h;
    pp_rect_t prog_bar;
    pp_rect_t hdr_fav;
    pp_rect_t hdr_dark;
    pp_rect_t r1_prev_ch;
    pp_rect_t r1_minus5;
    pp_rect_t r1_plus5;
    pp_rect_t r1_next_ch;
    pp_rect_t r2_minus;
    pp_rect_t r2_plus;
    pp_rect_t r2_cbz;
    pp_rect_t r2_ori;
    pp_rect_t r3_font;
    pp_rect_t r3_search;
} reader_menu_layout_t;

static void compute_reader_menu_layout(uint16_t cw, uint16_t ch, bool has_undo, reader_menu_layout_t *M) {
    memset(M, 0, sizeof(*M));
    bool landscape = (ch < 800);
    M->header_h = landscape ? 48 : 54;
    M->row_h    = landscape ? 60 : 74;
    M->undo_h   = has_undo ? (landscape ? 50 : 54) : 0;
    int gap     = landscape ? 10 : 12;

    M->mh = M->header_h + (has_undo ? (M->undo_h + gap) : 0) + 4 * M->row_h + 3 * gap + 22;
    M->my = ch - M->mh;

    // 紧贴菜单上沿停靠 42px 可触控进度跳转条（仅在阅读菜单展开态生效，杜绝正文阅读误触）。
    // Dock a 42px interactive progress scrubber just above M->my (active only while Reader Menu is open).
    int pb_h = landscape ? 36 : 42;
    M->prog_bar = (pp_rect_t){ 24, (int16_t)(M->my - pb_h - 4), (int16_t)(cw - 48), (int16_t)pb_h };

    // 浮层顶部状态条右侧留足 214px 给时钟与电量（含临界低电反色胶囊），左侧放置 [★ 收藏] 与 [深色] 快捷胶囊。
    // Reserve 214px on header right for clock + battery (incl. critical pill); place [★ 收藏] & [深色] to their left.
    int hb_h = M->header_h - 14;
    int hb_y = M->my + (M->header_h - hb_h) / 2;
    M->hdr_dark = (pp_rect_t){ (int16_t)(cw - 214 - 84), (int16_t)hb_y, 84, (int16_t)hb_h };
    M->hdr_fav  = (pp_rect_t){ (int16_t)(M->hdr_dark.x - 8 - 96), (int16_t)hb_y, 96, (int16_t)hb_h };

    int y = M->my + M->header_h + 8;
    if (has_undo) {
        M->undo_y = y;
        y += M->undo_h + gap;
    }
    for (int i = 0; i < 4; ++i) {
        M->row_y[i] = y;
        y += M->row_h + gap;
    }

    // Row 1 四钮与中间 106px 进度区同源计算，确保横竖屏绘制与触控命中 100% 重合。
    // Compute Row 1 buttons & center 106px progress gap once for identical render and touch hitboxes.
    const int r1_gap = 10;
    const int b4_w   = ((int)cw - 48 - 106 - r1_gap * 4) / 4;
    const int rx3    = (int)cw - 24 - b4_w * 2 - r1_gap;
    M->r1_prev_ch = (pp_rect_t){ 24, (int16_t)M->row_y[0], (int16_t)b4_w, (int16_t)M->row_h };
    M->r1_minus5  = (pp_rect_t){ (int16_t)(24 + b4_w + r1_gap), (int16_t)M->row_y[0], (int16_t)b4_w, (int16_t)M->row_h };
    M->r1_plus5   = (pp_rect_t){ (int16_t)rx3, (int16_t)M->row_y[0], (int16_t)b4_w, (int16_t)M->row_h };
    M->r1_next_ch = (pp_rect_t){ (int16_t)(rx3 + b4_w + r1_gap), (int16_t)M->row_y[0], (int16_t)b4_w, (int16_t)M->row_h };

    int r2y = M->row_y[1];
    M->r2_minus = (pp_rect_t){ 170, (int16_t)r2y, 82, (int16_t)M->row_h };
    M->r2_plus  = (pp_rect_t){ 260, (int16_t)r2y, 82, (int16_t)M->row_h };
    M->r2_cbz   = (pp_rect_t){ 24, (int16_t)r2y, 318, (int16_t)M->row_h };
    M->r2_ori   = (pp_rect_t){ 354, (int16_t)r2y, (int16_t)(cw - 24 - 354), (int16_t)M->row_h };

    int r3y = M->row_y[2];
    const int sw_btn = 116;
    M->r3_font   = (pp_rect_t){ 24, (int16_t)r3y, (int16_t)(cw - 48 - sw_btn - 10), (int16_t)M->row_h };
    M->r3_search = (pp_rect_t){ (int16_t)(cw - 24 - sw_btn), (int16_t)r3y, (int16_t)sw_btn, (int16_t)M->row_h };
}

typedef struct {
    int       ph;
    int       py;
    pp_rect_t tab_dict;
    pp_rect_t tab_excerpt;
    pp_rect_t btn_search;
    pp_rect_t btn_close;
    // 词典动作按钮 / Dictionary action buttons
    pp_rect_t btn_shrink;
    pp_rect_t btn_expand;
    pp_rect_t btn_clip;
    pp_rect_t btn_miss_to_exc;
    // 摘录动作区 / Excerpt action rows
    int       exc_row1_y;
    int       exc_row2_y;
    int       exc_left_w;
} lookup_popover_layout_t;

static void compute_lookup_popover_layout(uint16_t cw, uint16_t ch, bool is_excerpt,
                                          lookup_popover_layout_t *P) {
    memset(P, 0, sizeof(*P));
    bool landscape = (ch < 800);
    P->ph = is_excerpt ? (landscape ? 356 : 472) : (landscape ? 326 : 436);
    P->py = ch - P->ph;

    int tab_y = P->py + 10;
    int tab_h = 46;
    P->tab_dict    = (pp_rect_t){ 20,  (int16_t)tab_y, 156, (int16_t)tab_h };
    P->tab_excerpt = (pp_rect_t){ 184, (int16_t)tab_y, 156, (int16_t)tab_h };
    P->btn_search  = (pp_rect_t){ 348, (int16_t)tab_y, 124, (int16_t)tab_h };
    P->btn_close   = (pp_rect_t){ (int16_t)(cw - 20 - 58), (int16_t)tab_y, 58, (int16_t)tab_h };

    int act_y = P->py + 70;
    int act_h = 46;
    P->btn_clip   = (pp_rect_t){ (int16_t)(cw - 20 - 86), (int16_t)act_y, 86, (int16_t)act_h };
    P->btn_expand = (pp_rect_t){ (int16_t)(P->btn_clip.x - 8 - 88), (int16_t)act_y, 88, (int16_t)act_h };
    P->btn_shrink = (pp_rect_t){ (int16_t)(P->btn_expand.x - 8 - 88), (int16_t)act_y, 88, (int16_t)act_h };

    P->btn_miss_to_exc = (pp_rect_t){ 24, (int16_t)(P->py + P->ph - 120), (int16_t)(cw - 48), 54 };

    P->exc_row1_y = P->py + P->ph - 134;
    P->exc_row2_y = P->py + P->ph - 70;
    P->exc_left_w = ((cw - 56) * 2) / 5;
}

/* ---- 四大核心视图与半屏卡片绘制 / View Renderers ---- */

static void render_view_library(pp_canvas_t *c) {
    pp_canvas_clear(c);

    lib_layout_t L;
    compute_library_layout(c->width, c->height, &L);

    char top_left[PP_MAX_PATH];
    if (s_app.cur_rel_dir[0]) {
        snprintf(top_left, sizeof(top_left), "◀ 返回上级 · %s", s_app.cur_rel_dir);
    } else {
        snprintf(top_left, sizeof(top_left), "墨简书架");
    }

    int extra_reserve = L.btn_settings.w + 36;
    if (L.btn_stats.w > 0)  extra_reserve += L.btn_stats.w + 10;
    if (L.btn_filter.w > 0) extra_reserve += L.btn_filter.w + 10;
    draw_topbar_ex(c, top_left, NULL, false, extra_reserve);
    if (L.btn_filter.w > 0) {
        draw_button_ex(c, L.btn_filter, "仅未读", PP_UI_PX_BADGE, s_app.lib_filter_unread, false);
    }
    if (L.btn_stats.w > 0) {
        draw_button_ex(c, L.btn_stats, "阅读记录", PP_UI_PX_BADGE, false, false);
    }
    draw_button_ex(c, L.btn_settings, "设置", PP_UI_PX_BADGE, false, false);

    // Crash Guard 安全恢复提示横幅
    if (s_app.banner_msg[0]) {
        int by = L.top_h + 6;
        pp_canvas_fill_rect(c, 20, by, c->width - 40, 48, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                          32, by + 12, c->width - 64, s_app.banner_msg);
    }

    // 置顶「继续阅读」大卡片（左侧展示 .cov 96×132 中式线装书封）
    if (s_app.has_resume_card) {
        pp_rect_t card = { 20, (int16_t)L.resume_y, (int16_t)(c->width - 40), (int16_t)L.resume_h };
        pp_canvas_fill_rect(c, card.x, card.y, card.w, card.h, PP_GRAY_PAPER_TINT);
        pp_canvas_stroke_rect(c, card.x, card.y, card.w, card.h,
                              s_app.lib_focus_idx == 0 ? 3 : 2, PP_GRAY_BLACK);

        char resume_title[PP_MAX_NAME] = { 0 };
        if (s_app.resume_anchor.book_path[0]) {
            pp_book_clean_filename_title(s_app.resume_anchor.book_path, resume_title, sizeof(resume_title));
        }
        const char *rt = resume_title[0] ? resume_title : s_app.resume_anchor.book_title;

        const char *cov_tag = s_app.resume_anchor.format[0] ? s_app.resume_anchor.format : "藏书";
        uint8_t *cov_4bpp = s_app.scratch_cover_4bpp;
        if (pp_store_get_or_build_mini_cover(s_app.resume_anchor.book_crc32,
                                             rt, cov_tag, cov_4bpp)) {
            int cy = card.y + (card.h - PP_COVER_THUMB_H) / 2;
            pp_canvas_blit_4bpp(c, card.x + 16, cy, cov_4bpp, PP_COVER_THUMB_W, PP_COVER_THUMB_H);
        }

        const int tx = card.x + 130;
        const int tw = card.w - 146;
        pp_canvas_fill_rect(c, tx, card.y + 16, 114, 34, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 3, PP_GRAY_WHITE,
                          tx + 9, card.y + 21, 100, "继续阅读");

        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 2, PP_GRAY_BLACK,
                          tx, card.y + 62, tw, rt);

        char sub[160];
        uint32_t rmin = s_app.resume_anchor.total_read_sec / 60U;
        if (rmin > 0) {
            snprintf(sub, sizeof(sub), "%s · 已读 %u%% · %u 分钟",
                     s_app.resume_anchor.chapter_name[0] ? s_app.resume_anchor.chapter_name : "正文",
                     (unsigned)s_app.resume_anchor.progress_pct, (unsigned)rmin);
        } else {
            snprintf(sub, sizeof(sub), "%s · 已读 %u%%",
                     s_app.resume_anchor.chapter_name[0] ? s_app.resume_anchor.chapter_name : "正文",
                     (unsigned)s_app.resume_anchor.progress_pct);
        }
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          tx, card.y + card.h - 42, tw - 108, sub);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                          card.x + card.w - 108, card.y + card.h - 46, 98, "继续 ▶");
    }

    // 全新空 TF 卡零迷茫双大按钮引导态
    if (s_app.empty_sd_card) {
        int bw = (c->width - 80 - 20) / 2;
        pp_rect_t b_wifi = { 40, (int16_t)L.empty_y, (int16_t)bw, (int16_t)L.empty_h };
        pp_rect_t b_usb  = { (int16_t)(40 + bw + 20), (int16_t)L.empty_y, (int16_t)bw, (int16_t)L.empty_h };
        draw_button(c, b_wifi, "手机扫码传书", true);
        draw_button(c, b_usb, "电脑 U 盘模式", false);
    }

    int list_focus = s_app.has_resume_card ? (s_app.lib_focus_idx - 1) : s_app.lib_focus_idx;
    if (list_focus >= 0) s_app.lib_page = list_focus / L.per_page;
    else s_app.lib_page = 0;
    int total_pages = 1;
    int start_idx   = 0;
    for (int pass = 0; pass < 2; ++pass) {
        total_pages = (s_app.lib_view_count + L.per_page - 1) / L.per_page;
        if (total_pages < 1) total_pages = 1;
        if (s_app.lib_page >= total_pages) s_app.lib_page = total_pages - 1;
        if (s_app.lib_page < 0) s_app.lib_page = 0;

        start_idx = s_app.lib_page * L.per_page;
        if (!ensure_visible_lib_metadata(start_idx, L.per_page)) {
            break;
        }
        // 惰性补齐旧版 .pos 后若状态变化，即时重排与重建筛选视图，防止已读书残留在「仅未读」列表中。
        // Re-sort and rebuild filtered view if lazy .pos probing revealed read progress.
        if (s_app.lib_count > 1) {
            qsort(s_app.lib_items, (size_t)s_app.lib_count, sizeof(lib_item_t), cmp_lib_items);
        }
        rebuild_library_view();
        list_focus = s_app.has_resume_card ? (s_app.lib_focus_idx - 1) : s_app.lib_focus_idx;
    }

    if ((s_app.lib_filter_unread || s_app.lib_filter_favorite) && s_app.lib_view_count == 0) {
        const char *empty_t = s_app.lib_filter_favorite ? "当前目录暂无收藏书籍" : "当前目录暂无未读书籍";
        const char *empty_s = s_app.lib_filter_favorite
                                  ? "长按书架书目或在阅读菜单点「★」可加入收藏"
                                  : "轻触顶部「仅未读」查看全部书籍";
        int tw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, empty_t);
        int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, empty_s);
        int mid_y = L.list_y + (L.footer_y - L.list_y) / 2;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                          (c->width - tw) / 2, mid_y - 36, c->width - 48, empty_t);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          (c->width - sw) / 2, mid_y + 12, c->width - 48, empty_s);
    }

    for (int r = 0; r < L.per_page && (start_idx + r) < s_app.lib_view_count; ++r) {
        const lib_item_t *it = &s_app.lib_items[s_app.lib_view_idx[start_idx + r]];
        int ry = L.list_y + r * L.row_h;
        bool focused = (list_focus == start_idx + r);

        if (focused) {
            pp_canvas_fill_rect(c, 16, ry + 4, c->width - 32, L.row_h - 8, PP_GRAY_PAPER_TINT);
            pp_canvas_fill_rect(c, 16, ry + 4, 4, L.row_h - 8, PP_GRAY_BLACK);
        }
        pp_canvas_hline(c, 24, ry + L.row_h - 1, c->width - 48, PP_GRAY_LIGHT);

        char meta[64];
        const char *fcode = it->fmt_code[0] ? it->fmt_code : "TXT";
        if (it->is_dir) {
            snprintf(meta, sizeof(meta), "%u 本 ▶", (unsigned)it->sub_count);
        } else if (it->has_progress && it->progress_pct >= 100) {
            snprintf(meta, sizeof(meta), "%s · 已读完", fcode);
        } else if (it->has_progress && it->read_min > 0) {
            snprintf(meta, sizeof(meta), "%s · %u%% · %u 分",
                     fcode, (unsigned)it->progress_pct, (unsigned)it->read_min);
        } else if (it->has_progress) {
            snprintf(meta, sizeof(meta), "%s · 已读 %u%%", fcode, (unsigned)it->progress_pct);
        } else {
            snprintf(meta, sizeof(meta), "%s · 未读", fcode);
        }
        int mw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, meta);
        int meta_x = c->width - 28 - mw;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          meta_x, ry + (L.row_h - PP_UI_PX_FOOTER) / 2, mw + 6, meta);

        char label[PP_MAX_NAME + 20];
        const char *prefix = it->is_dir ? "[目录]" : (it->is_favorite ? "★" : "·");
        snprintf(label, sizeof(label), "%s  %s", prefix, it->display);
        int title_max_w = meta_x - 48;
        if (title_max_w < 120) title_max_w = 120;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, focused ? 1 : 0, 2,
                          PP_GRAY_BLACK, 30, ry + (L.row_h - PP_UI_PX_MD) / 2, title_max_w, label);
    }

    // 专属底栏分页与排序/收藏条：[◀ 上页] [排序]  X / Y  [★ 收藏] [下页 ▶]
    // Dedicated bottom bar: [Prev] [Sort] | Page X/Y | [★ Fav] [Next]
    static const char *const k_sort_short[PP_LIB_SORT_COUNT] = {
        "状态序", "最近序", "进度序", "时间序", "书名序"
    };
    pp_canvas_fill_rect(c, 0, L.footer_y, c->width, L.footer_h, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, L.footer_y, c->width, PP_GRAY_BLACK);

    draw_button_ex(c, L.btn_prev_page, "◀ 上页", PP_UI_PX_FOOTER, false, s_app.lib_page <= 0);
    draw_button_ex(c, L.btn_sort, k_sort_short[s_app.cfg.lib_sort_mode % PP_LIB_SORT_COUNT],
                   PP_UI_PX_FOOTER, s_app.cfg.lib_sort_mode != PP_LIB_SORT_STATUS, false);

    char pg_str[48];
    if (s_app.lib_filter_favorite) {
        snprintf(pg_str, sizeof(pg_str), "藏 %d/%d", s_app.lib_page + 1, total_pages);
    } else if (s_app.lib_filter_unread) {
        snprintf(pg_str, sizeof(pg_str), "未 %d/%d", s_app.lib_page + 1, total_pages);
    } else {
        snprintf(pg_str, sizeof(pg_str), "%d / %d", s_app.lib_page + 1, total_pages);
    }
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, pg_str);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                      (c->width - pw) / 2, L.footer_y + (L.footer_h - PP_UI_PX_BADGE) / 2,
                      pw + 8, pg_str);

    draw_button_ex(c, L.btn_fav, "★ 收藏", PP_UI_PX_FOOTER, s_app.lib_filter_favorite, false);
    draw_button_ex(c, L.btn_next_page, "下页 ▶", PP_UI_PX_FOOTER, false,
                   s_app.lib_page + 1 >= total_pages);

    if (s_app.toast_msg[0]) {
        draw_toast_banner(c, L.footer_y - 48);
    }
}

static void render_plato_footer(pp_canvas_t *c) {
    if (!s_app.cfg.style.show_footer || !s_app.doc) return;
    const int foot_h = 58;
    const int foot_y = c->height - foot_h;
    pp_canvas_fill_rect(c, 0, foot_y, c->width, foot_h, PP_GRAY_WHITE);

    uint8_t pct = pp_book_progress_pct(s_app.doc);
    char pstr[32];
    snprintf(pstr, sizeof(pstr), "%u%%", (unsigned)pct);

    int right_edge = c->width - s_app.cfg.style.margin_h_px;
    int bat_w = draw_status_battery(c, right_edge, foot_y + 13, PP_UI_PX_FOOTER);
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pstr);
    int pct_x = right_edge - bat_w - 16 - pw;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      pct_x, foot_y + 13, pw + 6, pstr);

    const char *ch_name = pp_book_chapter_title(s_app.doc);
    int ch_max_w = pct_x - s_app.cfg.style.margin_h_px - 16;
    if (ch_max_w < 80) ch_max_w = 80;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      s_app.cfg.style.margin_h_px, foot_y + 13, ch_max_w, ch_name);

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

static void render_onboarding_overlay(pp_canvas_t *c) {
    bool landscape = (c->height < 800);
    int mx = 20, my = 24;
    int bw = c->width - 40;
    int bh = c->height - 48;

    pp_canvas_fill_rect(c, mx, my, bw, bh, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, mx, my, bw, bh, 3, PP_GRAY_BLACK);

    // 顶栏：标题 + 右上角实时电量
    const char *head = "墨简 · 一图上手导览";
    uint8_t head_px = landscape ? PP_UI_PX_MD : PP_UI_PX_LG;
    int hdr_h = landscape ? 62 : 76;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, head_px, 1, 2, PP_GRAY_BLACK,
                      mx + 24, my + (hdr_h - (int)head_px) / 2, bw - 160, head);
    (void)draw_status_battery(c, mx + bw - 20, my + (hdr_h - PP_UI_PX_FOOTER) / 2, PP_UI_PX_FOOTER);
    pp_canvas_hline(c, mx + 20, my + hdr_h, bw - 40, PP_GRAY_BLACK);

    // 上区：三段触控热区示意图（独立成块，不挤压下方操作说明）
    int sx = mx + 22;
    int sy = my + hdr_h + (landscape ? 12 : 20);
    int sw = bw - 44;
    int sh = landscape ? 132 : 240;
    pp_canvas_fill_rect(c, sx, sy, sw, sh, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, sx, sy, sw, sh, 2, PP_GRAY_BLACK);

    int z1 = sx + sw / 4;
    int z2 = sx + (sw * 3) / 4;
    pp_canvas_dashed_vline(c, z1, sy + 10, sh - 20, 8, 6, PP_GRAY_DARK);
    pp_canvas_dashed_vline(c, z2, sy + 10, sh - 20, 8, 6, PP_GRAY_DARK);

    bool mirrored = (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L);
    const char *l_lbl = mirrored ? "下一页" : "上一页";
    const char *r_lbl = mirrored ? "上一页" : "下一页";

    int zw_side = sw / 4;
    int zw_mid  = z2 - z1;
    int lw_t = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, l_lbl);
    int rw_t = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, r_lbl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      sx + (zw_side - pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, "左 25%")) / 2,
                      sy + sh / 2 - 36, zw_side - 8, "左 25%");
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                      sx + (zw_side - lw_t) / 2, sy + sh / 2 + 2, zw_side - 8, l_lbl);

    const char *mid_top = "中区 50%";
    const char *mid_l1  = "轻触：快捷菜单";
    const char *mid_l2  = "长按：查词 / 摘录";
    int mt_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, mid_top);
    int m1_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, mid_l1);
    int m2_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, mid_l2);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      z1 + (zw_mid - mt_w) / 2, sy + (landscape ? 14 : 44), zw_mid - 16, mid_top);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                      z1 + (zw_mid - m1_w) / 2, sy + (landscape ? 46 : 94), zw_mid - 16, mid_l1);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_BLACK,
                      z1 + (zw_mid - m2_w) / 2, sy + (landscape ? 88 : 148), zw_mid - 16, mid_l2);

    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      z2 + (zw_side - pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, "右 25%")) / 2,
                      sy + sh / 2 - 36, zw_side - 8, "右 25%");
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                      z2 + (zw_side - rw_t) / 2, sy + sh / 2 + 2, zw_side - 8, r_lbl);

    // 下区：全宽自动折行五条核心手势（使用已校验字形 ◆ 与 ★，绝不出现缺字方框与截断）
    // Lower full-width auto-wrapped gesture guide using verified glyphs (◆ and ★), zero truncation.
    const char *tips[] = {
        "◆ 下巴三键：KEY1 上一页，KEY2 呼出菜单，KEY3 下一页",
        "◆ 长按正文任意字词：打开「查词 / 摘录」双签浮层",
        "◆ 轻触 [注 1] 或插图：页内预览注释 / 横屏放大看图",
        "★ 任意界面长按 KEY2：一键保存进度并返回书架",
        "★ 短按右侧实体电源键：定格当前页进入零耗电休眠",
    };

    int btn_h = landscape ? 56 : 68;
    int btn_y = my + bh - btn_h - (landscape ? 16 : 24);
    int ty    = sy + sh + (landscape ? 14 : 28);
    uint8_t tip_px  = landscape ? PP_UI_PX_FOOTER : PP_UI_PX_BADGE;
    int     tip_lh  = landscape ? 32 : 40;
    int     tip_gap = landscape ? 8 : 16;

    for (size_t i = 0; i < sizeof(tips) / sizeof(tips[0]); ++i) {
        int rem_h = btn_y - 12 - ty;
        if (rem_h < (int)tip_px) break;
        ty = draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, tip_px,
                                          i >= 3 ? 1 : 0, 2, PP_GRAY_BLACK,
                                          mx + 28, ty, bw - 56, rem_h, tip_lh, tips[i]);
        ty += tip_gap;
    }

    const char *cta = (s_app.view == PP_VIEW_SETTINGS)
                          ? "轻触任意处或按任意键返回设置"
                          : "轻触任意处或按任意键开始阅读";
    draw_button(c, (pp_rect_t){ (int16_t)(mx + 36), (int16_t)btn_y, (int16_t)(bw - 72), (int16_t)btn_h },
                cta, true);
}

// 渲染设置页「开源致谢」卡片浮层：竖屏单列、横屏双列自适应排布，集中致谢引用项目与社区生态。
// Render the Settings Open-Source Credits overlay (1-col portrait, 2-col landscape) crediting upstream projects.
static void render_credits_overlay(pp_canvas_t *c) {
    typedef struct {
        const char *name;
        const char *desc;
    } credit_item_t;

    static const credit_item_t k_credits[] = {
        {
            "◆ MindReset / read_pico_firmware (Apache-2.0)",
            "小纸 Pico 官方板级 BSP、CW32L010 PMU 协议、120MHz HPM 与面板波形表",
        },
        {
            "◆ vroland / epdiy (LGPL-3.0-or-later)",
            "ESP32-S3 16-bit LCD 并口墨水屏扫描渲染驱动与灰阶波形管线",
        },
        {
            "◆ ESP-IDF / esp_tinyusb / littlefs (Apache-2.0 / BSD)",
            "ESP-IDF v6.1、TinyUSB U 盘、抗掉电 LittleFS 与 pwm_audio 底座",
        },
        {
            "◆ nothings/stb & ChaN TJpgDec (MIT / PD)",
            "stb_truetype 字体光栅化、stb_image 与 tjpgd 硬件缩图插图解码",
        },
        {
            "◆ Warren2060 / ChillDuanSans (SIL OFL-1.1)",
            "寒蝉端黑体：内置界面与兜底中文字库子集（builtin_subset.ttf）来源",
        },
        {
            "◆ CrossMux / kiikoread / Folio / Plato (开源社区)",
            "致谢墨水屏社区启发：CJK 标点挤压、UI 字体隔离、合并刷屏与线装书封",
        },
        {
            "◆ chinese-xinhua / ECDICT / esptool-js (MIT)",
            "本地离线词典开源词库规范与 WebSerial 浏览器向导式刷机生态",
        },
    };

    bool landscape = (c->height < 800);
    int mx = 20, my = 24;
    int bw = c->width - 40;
    int bh = c->height - 48;

    pp_canvas_fill_rect(c, mx, my, bw, bh, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, mx, my, bw, bh, 3, PP_GRAY_BLACK);

    const char *head = "开源致谢 · 引用项目";
    uint8_t head_px = landscape ? PP_UI_PX_MD : PP_UI_PX_LG;
    int hdr_h = landscape ? 58 : 74;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, head_px, 1, 2, PP_GRAY_BLACK,
                      mx + 24, my + (hdr_h - (int)head_px) / 2, bw - 220, head);

    const char *ver = PP_FW_NAME_FULL " " PP_FW_VERSION;
    int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, ver);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      mx + bw - 24 - vw, my + (hdr_h - PP_UI_PX_FOOTER) / 2, vw + 6, ver);
    pp_canvas_hline(c, mx + 20, my + hdr_h, bw - 40, PP_GRAY_BLACK);

    int intro_y = my + hdr_h + (landscape ? 10 : 16);
    const char *intro = "墨简基于以下开源项目与小纸 Pico 社区生态构建，谨致谢意：";
    int body_top = draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                                mx + 24, intro_y, bw - 48, landscape ? 32 : 56, 30, intro);
    body_top += (landscape ? 8 : 10);

    int btn_h = landscape ? 54 : 66;
    int btn_y = my + bh - btn_h - (landscape ? 14 : 22);
    int avail_h = btn_y - 12 - body_top;
    size_t count = sizeof(k_credits) / sizeof(k_credits[0]);

    if (landscape) {
        // 横屏 2 列 × 4 行布局，确保 7 项致谢与许可声明全量清晰可见。
        // Landscape 2-column × 4-row grid so all 7 credits + license note fit cleanly.
        int col_gap = 24;
        int col_w   = (bw - 48 - col_gap) / 2;
        int row_h   = avail_h / 4;
        if (row_h < 84) row_h = 84;
        for (size_t i = 0; i < count; ++i) {
            int col = (int)(i / 4);
            int row = (int)(i % 4);
            int ix  = mx + 24 + col * (col_w + col_gap);
            int iy  = body_top + row * row_h;
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 2, PP_GRAY_BLACK,
                              ix, iy + 2, col_w, k_credits[i].name);
            draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                         ix + 16, iy + 32, col_w - 16, row_h - 36, 28, k_credits[i].desc);
            if (row < 3) {
                pp_canvas_hline(c, ix, iy + row_h - 4, col_w, PP_GRAY_LIGHT);
            }
        }
        // 右列第 4 格：墨简核心许可说明 / Right col slot 4: PicoPure core license note
        int nx = mx + 24 + col_w + col_gap;
        int ny = body_top + 3 * row_h;
        pp_canvas_fill_rect(c, nx, ny + 2, col_w, row_h - 8, PP_GRAY_PAPER_TINT);
        pp_canvas_stroke_rect(c, nx, ny + 2, col_w, row_h - 8, 1, PP_GRAY_LIGHT);
        draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                     nx + 14, ny + 12, col_w - 28, row_h - 20, 28,
                                     "墨简核心层 (picopure_core / board_hal) 采用 MIT 许可，完整声明见仓库 LICENSE 与 README。");
    } else {
        int row_h = avail_h / (int)count;
        if (row_h < 96) row_h = 96;
        for (size_t i = 0; i < count; ++i) {
            int iy = body_top + (int)i * row_h;
            if (iy + 48 > btn_y - 10) break;
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                              mx + 24, iy + 4, bw - 48, k_credits[i].name);
            draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                         mx + 40, iy + 40, bw - 64, row_h - 46, 32, k_credits[i].desc);
            if (i + 1 < count) {
                pp_canvas_hline(c, mx + 24, iy + row_h - 4, bw - 48, PP_GRAY_LIGHT);
            }
        }
    }

    draw_button(c, (pp_rect_t){ (int16_t)(mx + 36), (int16_t)btn_y, (int16_t)(bw - 72), (int16_t)btn_h },
                "轻触任意处或按任意键返回设置", true);
}

static void render_reader_base_and_overlays(pp_canvas_t *c, bool partial_popover_only) {
    int hl_s = -1, hl_e = -1;
    if (s_app.view == PP_VIEW_DICT_POPOVER) {
        if (s_app.dict_res.found) {
            const pp_dict_match_t *m = &s_app.dict_res.candidates[s_app.dict_res.active_idx];
            hl_s = m->glyph_start;
            hl_e = m->glyph_end;
        } else if (s_app.long_press_glyph >= 0 && s_app.long_press_glyph < (int)s_app.cur_page.glyph_count) {
            hl_s = s_app.long_press_glyph;
            hl_e = s_app.long_press_glyph + 1;
        }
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

    // 局部浮层刷新弹 Toast 时先清理顶部背景条，避免叠压旧 Toast 残影。
    // Clear the top toast band on partial popover updates so narrower toasts do not leave artifacts.
    if (partial_popover_only && s_app.toast_msg[0]) {
        pp_canvas_fill_rect(c, 0, 8, c->width, 44, PP_GRAY_WHITE);
    }
    draw_toast_banner(c, 10);

    // 1. 页内注释半屏卡片
    if (s_app.view == PP_VIEW_FOOTNOTE_POPOVER) {
        const int ph = c->height < 800 ? 292 : 396;
        const int py = c->height - ph;
        pp_canvas_fill_rect(c, 0, py, c->width, ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, py, c->width, 3, PP_GRAY_BLACK);

        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                          24, py + 16, c->width - 180, "页内注释预览（免跳转）");
        const char *cls_lbl = "轻触关闭 ×";
        int cw_c = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, cls_lbl);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          c->width - 24 - cw_c, py + 18, cw_c + 6, cls_lbl);
        pp_canvas_hline(c, 20, py + 60, c->width - 40, PP_GRAY_LIGHT);

        draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_MD,
                                  24, py + 74, c->width - 48, ph - 144, 44, s_app.active_footnote);
        render_plato_footer(c);
        return;
    }

    // 1.5 全文已读完轻量收官浮层（提供一键返回书架入口）
    if (s_app.view == PP_VIEW_BOOK_FINISHED_POPOVER) {
        book_finished_layout_t F;
        compute_book_finished_layout(c->width, c->height, &F);
        pp_canvas_fill_rect(c, 0, F.py, c->width, F.ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, F.py, c->width, 3, PP_GRAY_BLACK);

        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                          24, F.py + 18, c->width - 240, "全书已读完");
        const char *hint = "轻触上方留在末页";
        int hw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, hint);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          c->width - 24 - hw, F.py + 22, hw + 6, hint);
        pp_canvas_hline(c, 20, F.py + 64, c->width - 40, PP_GRAY_LIGHT);

        const char *btitle = s_app.doc ? pp_book_title(s_app.doc) : "当前书籍";
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                          24, F.py + 80, c->width - 48, btitle);

        char summary[128];
        int ch_cnt = s_app.doc ? pp_book_chapter_count(s_app.doc) : 0;
        if (ch_cnt > 1) {
            snprintf(summary, sizeof(summary), "已读 100%% · 共 %d 章 · 进度已自动保存", ch_cnt);
        } else {
            snprintf(summary, sizeof(summary), "已读 100%% · 进度已自动保存");
        }
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          24, F.py + 124, c->width - 48, summary);

        draw_button_ex(c, F.btn_stay,    "留在末页",        PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, F.btn_library, "返回书架 (KEY2)", PP_UI_PX_BADGE, true,  false);
        return;
    }

    // 2. 确定性双签「查词 / 摘录」浮层 — 离线查词页签 (PP_VIEW_DICT_POPOVER)
    if (s_app.view == PP_VIEW_DICT_POPOVER) {
        lookup_popover_layout_t P;
        compute_lookup_popover_layout(c->width, c->height, false, &P);

        pp_canvas_fill_rect(c, 0, P.py, c->width, P.ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, P.py, c->width, 3, PP_GRAY_BLACK);

        draw_button_ex(c, P.tab_dict,    "离线查词", PP_UI_PX_BADGE, true,  false);
        draw_button_ex(c, P.tab_excerpt, "摘录此句", PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, P.btn_search,  "搜本章",   PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, P.btn_close,   "×",       PP_UI_PX_MD,    false, false);
        pp_canvas_hline(c, 20, P.py + 62, c->width - 40, PP_GRAY_LIGHT);

        if (s_app.dict_res.found) {
            const pp_dict_match_t *cur = &s_app.dict_res.candidates[s_app.dict_res.active_idx];
            char head_line[160];
            if (cur->phonetic[0]) {
                snprintf(head_line, sizeof(head_line), "【%s】 %s", cur->headword, cur->phonetic);
            } else {
                snprintf(head_line, sizeof(head_line), "【%s】", cur->headword);
            }
            int head_max_w = P.btn_shrink.x - 32;
            if (head_max_w < 120) head_max_w = 120;
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                              24, P.py + 76, head_max_w, head_line);

            draw_button_ex(c, P.btn_shrink, "-缩字", PP_UI_PX_FOOTER, false,
                           s_app.dict_res.active_idx + 1 >= s_app.dict_res.count);
            draw_button_ex(c, P.btn_expand, "+扩词", PP_UI_PX_FOOTER, false,
                           s_app.dict_res.active_idx == 0);
            draw_button_ex(c, P.btn_clip,   "摘词",  PP_UI_PX_FOOTER, true, false);

            pp_canvas_hline(c, 20, P.py + 124, c->width - 40, PP_GRAY_LIGHT);
            draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_MD,
                                      24, P.py + 136, c->width - 48, P.ph - 204, 44, cur->definition);
        } else {
            char snippet[32] = { 0 };
            if (s_app.long_press_glyph >= 0 && s_app.long_press_glyph < (int)s_app.cur_page.glyph_count) {
                int end_g = s_app.long_press_glyph + 2;
                if (end_g > (int)s_app.cur_page.glyph_count) end_g = (int)s_app.cur_page.glyph_count;
                pp_typeset_extract_span_text(&s_app.cur_page, s_app.long_press_glyph, end_g,
                                             snippet, sizeof(snippet));
            }
            char head_line[96];
            if (snippet[0]) {
                snprintf(head_line, sizeof(head_line), "【%s】 本地词典暂未收录", snippet);
            } else {
                snprintf(head_line, sizeof(head_line), "本地词典暂未收录该词条");
            }
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                              24, P.py + 78, c->width - 48, head_line);
            pp_dict_status_t dstat;
            pp_dict_get_status(&dstat);
            char hint_msg[256];
            if (dstat.external_count > 0) {
                snprintf(hint_msg, sizeof(hint_msg),
                         "已启用 %u 本外置词典（%s），暂未收录该词；可点击下方按钮摘录当前整句。",
                         (unsigned)dstat.external_count, dstat.external_names);
            } else if (dstat.last_issue[0]) {
                snprintf(hint_msg, sizeof(hint_msg),
                         "外置词典未启用：%s。支持 .pdict 与 StarDict (.ifo/.idx/.dict/.dict.dz) 放入 /Dicts。",
                         dstat.last_issue);
            } else {
                snprintf(hint_msg, sizeof(hint_msg),
                         "当前仅启用内置基础词典，可将 .pdict 或 StarDict (.ifo/.idx/.dict/.dict.dz) 放入 /Dicts（支持子目录）。");
            }
            draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                                         24, P.py + 128, c->width - 48, P.btn_miss_to_exc.y - (P.py + 136), 38,
                                         hint_msg);
            draw_button(c, P.btn_miss_to_exc, "切换至「摘录此句」收藏当前句子 ▶", true);
        }
        render_plato_footer(c);
        return;
    }

    // 2b. 确定性双签「查词 / 摘录」浮层 — 智能自然句摘录页签 (PP_VIEW_EXCERPT_POPOVER)
    if (s_app.view == PP_VIEW_EXCERPT_POPOVER) {
        lookup_popover_layout_t P;
        compute_lookup_popover_layout(c->width, c->height, true, &P);

        pp_canvas_fill_rect(c, 0, P.py, c->width, P.ph, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, P.py, c->width, 3, PP_GRAY_BLACK);

        draw_button_ex(c, P.tab_dict,    "离线查词", PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, P.tab_excerpt, "摘录此句", PP_UI_PX_BADGE, true,  false);
        draw_button_ex(c, P.btn_search,  "搜本章",   PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, P.btn_close,   "×",       PP_UI_PX_MD,    false, false);
        pp_canvas_hline(c, 20, P.py + 62, c->width - 40, PP_GRAY_LIGHT);

        int sel_chars = (s_app.exc_sel_end > s_app.exc_sel_start)
                            ? (s_app.exc_sel_end - s_app.exc_sel_start)
                            : 0;
        char sel_meta[96];
        snprintf(sel_meta, sizeof(sel_meta), "已选 %d 字 · 轻触上方正文可重选句子", sel_chars);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          24, P.py + 70, c->width - 48, sel_meta);

        // 实时预览框
        int box_y = P.py + 104;
        int box_h = P.exc_row1_y - 12 - box_y;
        if (box_h < 68) box_h = 68;
        pp_canvas_fill_rect(c, 20, box_y, c->width - 40, box_h, PP_GRAY_PAPER_TINT);
        pp_canvas_stroke_rect(c, 20, box_y, c->width - 40, box_h, 1, PP_GRAY_BLACK);

        char quote_buf[512] = { 0 };
        pp_typeset_extract_span_text(&s_app.cur_page, s_app.exc_sel_start, s_app.exc_sel_end,
                                     quote_buf, sizeof(quote_buf));
        draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_BADGE,
                                  32, box_y + 10, c->width - 64, box_h - 16, 36, quote_buf);

        // 第一排：五键自然句边界调整 [◀ 上句] [◀ 前扩] [选整段] [后扩 ▶] [下句 ▶]
        const char *s_btns[5] = { "◀ 上句", "◀ 前扩", "选整段", "后扩 ▶", "下句 ▶" };
        int b5_w = (c->width - 40 - 8 * 4) / 5;
        for (int i = 0; i < 5; ++i) {
            int bx = 20 + i * (b5_w + 8);
            draw_button_ex(c, (pp_rect_t){ (int16_t)bx, (int16_t)P.exc_row1_y, (int16_t)b5_w, 54 },
                           s_btns[i], PP_UI_PX_FOOTER, false, false);
        }

        // 第二排：[摘录簿 (N)] + [✓ 保存金句 (KEY2)]
        int right_w = (c->width - 52) - P.exc_left_w;
        char nb_lbl[48];
        snprintf(nb_lbl, sizeof(nb_lbl), "摘录簿 (%d)", s_app.excerpt_count);
        draw_button(c, (pp_rect_t){ 20, (int16_t)P.exc_row2_y, (int16_t)P.exc_left_w, 56 }, nb_lbl, false);
        draw_button(c, (pp_rect_t){ (int16_t)(20 + P.exc_left_w + 12), (int16_t)P.exc_row2_y,
                                    (int16_t)right_w, 56 },
                    "✓ 保存金句 (KEY2)", true);
        return;
    }

    // 3. 阅读快捷控制半屏浮层 (PP_VIEW_READER_MENU)
    if (s_app.view == PP_VIEW_READER_MENU) {
        const bool has_undo = s_app.jump_undo.valid;
        reader_menu_layout_t M;
        compute_reader_menu_layout(c->width, c->height, has_undo, &M);

        // 菜单上沿停靠可点按进度直跳条（含章节刻度与当前位置圆点），正文常态隐藏防误触。
        // Docked interactive progress seek bar above the menu sheet (inactive in clean reader mode).
        pp_canvas_fill_rect(c, 0, M.prog_bar.y - 4, c->width, M.prog_bar.h + 8, PP_GRAY_WHITE);
        pp_canvas_hline(c, 0, M.prog_bar.y - 4, c->width, PP_GRAY_BLACK);
        const int track_x = M.prog_bar.x + 8;
        const int track_w = M.prog_bar.w - 16;
        const int track_y = M.prog_bar.y + M.prog_bar.h / 2 - 3;
        pp_canvas_fill_rect(c, track_x, track_y, track_w, 6, PP_GRAY_LIGHT);
        uint8_t cur_pct = pp_book_progress_pct(s_app.doc);
        int fill_w = (track_w * (int)cur_pct) / 100;
        if (fill_w > 0) {
            pp_canvas_fill_rect(c, track_x, track_y, fill_w, 6, PP_GRAY_BLACK);
        }
        int n_ch = pp_book_chapter_count(s_app.doc);
        if (n_ch > 1 && n_ch <= 80) {
            for (int ci = 1; ci < n_ch; ++ci) {
                const pp_chapter_entry_t *ce = pp_book_get_chapter(s_app.doc, ci);
                if (!ce) continue;
                int tx = track_x + (track_w * (int)ce->pct_mark) / 100;
                pp_canvas_fill_rect(c, tx, track_y - 3, 2, 12, PP_GRAY_DARK);
            }
        }
        int knob_x = track_x + fill_w - 7;
        if (knob_x < track_x) knob_x = track_x;
        if (knob_x > track_x + track_w - 14) knob_x = track_x + track_w - 14;
        pp_canvas_fill_rect(c, knob_x, track_y - 5, 14, 16, PP_GRAY_BLACK);
        pp_canvas_fill_rect(c, knob_x + 3, track_y - 2, 8, 10, PP_GRAY_WHITE);

        pp_canvas_fill_rect(c, 0, M.my, c->width, M.mh, PP_GRAY_WHITE);
        pp_canvas_fill_rect(c, 0, M.my, c->width, 3, PP_GRAY_BLACK);

        // 浮层顶部状态条：当前书名 + [★ 收藏] + [深色] + 时钟 + 矢量电量
        int hy = M.my + (M.header_h - PP_UI_PX_FOOTER) / 2;
        int bat_w = draw_status_battery(c, c->width - 20, hy, PP_UI_PX_FOOTER);
        char clk[16];
        snprintf(clk, sizeof(clk), "%02u:%02u",
                 (unsigned)(s_app.pmu.hour % 24), (unsigned)(s_app.pmu.minute % 60));
        int cw_clk = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, clk);
        int clk_x  = c->width - 20 - bat_w - 14 - cw_clk;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          clk_x, hy, cw_clk + 6, clk);

        bool cur_fav = false;
        if (s_app.doc) {
            pp_reading_anchor_t cur_anc;
            pp_book_fill_anchor(s_app.doc, &cur_anc);
            cur_fav = pp_store_is_favorite(cur_anc.book_crc32);
        }
        draw_button_ex(c, M.hdr_fav,  cur_fav ? "★ 已藏" : "☆ 收藏", PP_UI_PX_FOOTER, cur_fav, false);
        draw_button_ex(c, M.hdr_dark, s_app.cfg.dark_mode ? "深色 ✓" : "深色", PP_UI_PX_FOOTER,
                       s_app.cfg.dark_mode, false);

        const char *bk_title = s_app.doc ? pp_book_title(s_app.doc) : "墨简阅读";
        int title_max = M.hdr_fav.x - 32;
        if (title_max < 80) title_max = 80;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 2, PP_GRAY_BLACK,
                          24, hy, title_max, bk_title);
        pp_canvas_hline(c, 20, M.my + M.header_h, c->width - 40, PP_GRAY_LIGHT);

        if (has_undo) {
            char undo_lbl[96];
            snprintf(undo_lbl, sizeof(undo_lbl), "← 撤回跳转前原位置：%s", s_app.jump_undo.label);
            draw_button_ex(c, (pp_rect_t){ 24, (int16_t)M.undo_y, (int16_t)(c->width - 48), (int16_t)M.undo_h },
                           undo_lbl, PP_UI_PX_FOOTER, true, false);
        }

        // Row 1: [◀ 上章] [-5 页]  进度%  [+5 页] [下章 ▶]
        int ry = M.row_y[0];
        draw_button_ex(c, M.r1_prev_ch, "◀ 上章", PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, M.r1_minus5,  "-5 页",  PP_UI_PX_BADGE, false, false);

        char pct_lbl[16];
        snprintf(pct_lbl, sizeof(pct_lbl), "%u%%", (unsigned)pp_book_progress_pct(s_app.doc));
        int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, pct_lbl);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                          (c->width - pw) / 2, ry + (M.row_h - PP_UI_PX_MD) / 2, 100, pct_lbl);

        draw_button_ex(c, M.r1_plus5,   "+5 页",  PP_UI_PX_BADGE, false, false);
        draw_button_ex(c, M.r1_next_ch, "下章 ▶", PP_UI_PX_BADGE, false, false);

        // Row 2: 普通图书显示 字号 [A-] [A+]；CBZ 漫画动态替换为 [日漫左翻 / 常规右翻 ⇄]，右侧保持旋转切换
        ry = M.row_y[1];
        if (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ) {
            draw_button(c, M.r2_cbz,
                        s_app.cfg.cbz_rtl_manga ? "漫画：日漫左翻 (RTL) ⇄" : "漫画：常规右翻 (LTR) ⇄",
                        s_app.cfg.cbz_rtl_manga);
        } else {
            char sz_str[32];
            snprintf(sz_str, sizeof(sz_str), "字号 %u px", (unsigned)s_app.cfg.style.font_size_px);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_BLACK,
                              24, ry + (M.row_h - PP_UI_PX_BADGE) / 2, 142, sz_str);
            draw_button(c, M.r2_minus, "A-", false);
            draw_button(c, M.r2_plus,  "A+", false);
        }

        char ori_btn[48];
        snprintf(ori_btn, sizeof(ori_btn), "%s ⇄", orientation_label(s_app.cfg.orientation));
        draw_button(c, M.r2_ori, ori_btn, false);

        // Row 3: 左侧 [字体与版式精调专页] + 右侧 [本章搜索]
        // 优先保证右侧「(+字重) · 版式 ▶」完整可见，仅对超长第三方字体名做省略号截断。
        // Preserve the trailing "(+weight) · 版式 ▶" suffix by eliding only overly long font names.
        ensure_fonts_scanned();
        const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
        const char *fp_prefix = "字体：";
        char fp_suffix[40];
        snprintf(fp_suffix, sizeof(fp_suffix), " (+%u) · 版式 ▶",
                 (unsigned)s_app.cfg.style.weight_level);
        int fp_max_w = M.r3_font.w - 12;
        if (fp_max_w < 8) fp_max_w = 8;
        int fp_fixed_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, fp_prefix) +
                         pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, fp_suffix);
        char fp_short_name[PP_MAX_NAME];
        fit_utf8_with_ellipsis(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE,
                               fe->display_name, fp_max_w - fp_fixed_w,
                               fp_short_name, sizeof(fp_short_name));
        char fp_lbl[160];
        snprintf(fp_lbl, sizeof(fp_lbl), "%s%s%s", fp_prefix, fp_short_name, fp_suffix);
        draw_button(c, M.r3_font, fp_lbl, true);
        draw_button(c, M.r3_search, "搜索", false);

        // Row 4: [目录] [摘录] [全刷] [设置] [书架]
        ry = M.row_y[3];
        const char *r4_labels[5] = { "目录", "摘录", "全刷", "设置", "书架" };
        int b5_w = (c->width - 48 - 10 * 4) / 5;
        for (int i = 0; i < 5; ++i) {
            int bx = 24 + i * (b5_w + 10);
            draw_button(c, (pp_rect_t){ (int16_t)bx, (int16_t)ry, (int16_t)b5_w, (int16_t)M.row_h },
                        r4_labels[i], false);
        }
        return;
    }
}

static void draw_font_preview_box(pp_canvas_t *c, int top_h) {
    const pp_reader_style_t *st = &s_app.pending_style;
    const int prev_h = (c->height < 800) ? 148 : 264;
    pp_rect_t pbox = { 20, (int16_t)(top_h + 10), (int16_t)(c->width - 40), (int16_t)prev_h };
    pp_canvas_fill_rect(c, pbox.x, pbox.y, pbox.w, pbox.h, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, pbox.x, pbox.y, pbox.w, pbox.h, 2, PP_GRAY_BLACK);

    // 顶部实时预览窗自动折行渲染真实字号、合成加粗与 Gamma 黑度（不触发整章重排）。
    // Auto-wrapped live preview reflects body size, synthetic bold & Gamma contrast immediately.
    const char *sample_txt = "　　暮色四合，北风卷着碎雨轻敲窗纸。\n　　“一日色变，两日香变，三日味变。”";
    int lh = ((int)st->font_size_px * (int)st->line_height_x100 + 50) / 100;
    if (lh < (int)st->font_size_px + 4) lh = (int)st->font_size_px + 4;
    (void)draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_BODY, st->font_size_px,
                                       st->weight_level, st->contrast_mode, PP_GRAY_BLACK,
                                       pbox.x + 18, pbox.y + 14, pbox.w - 36, prev_h - 52, lh, sample_txt);

    int denom = (int)st->font_size_px + (int)st->letter_spacing_px;
    if (denom < 8) denom = 8;
    int cpl = (c->width - (int)st->margin_h_px * 2) / denom;
    char hint[96];
    snprintf(hint, sizeof(hint), "约 %d 字/行 · 长按底栏预设可存入当前版式", cpl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      pbox.x + 18, pbox.y + pbox.h - 32, pbox.w - 36, hint);
}

static void draw_font_panel_row(pp_canvas_t *c, int top_h, int i, bool clear_bg) {
    if (i < 0 || i >= 5) return;
    const pp_reader_style_t *st = &s_app.pending_style;
    const int prev_h   = (c->height < 800) ? 148 : 264;
    const int tab_y    = top_h + 10 + prev_h + 10;
    const int tab_h    = (c->height < 800) ? 52 : 60;
    const int rows_top = tab_y + tab_h + 6;
    const int preset_h = (c->height < 800) ? 70 : 80;
    const int preset_y = c->height - preset_h;
    const int row_h    = (preset_y - rows_top) / 5;
    const int ry       = rows_top + i * row_h;

    static const char *wt_names[4] = { "标准 0", "+1 微粗", "+2 中粗", "+3 浓黑" };
    static const char *ct_names[4] = { "柔和灰阶", "标准印刷", "浓郁锐利", "纯黑二值 (DU)" };
    static const char *im_names[3] = { "自动 16 灰阶", "黑白网点速刷", "仅占位框" };

    char label[48] = { 0 };
    char val[160]  = { 0 };
    if (s_app.font_panel_tab == 0) {
        if (i == 0) {
            const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
            snprintf(label, sizeof(label), "正文字体");
            const char *fn_prefix = "◀ ";
            char fn_suffix[32];
            snprintf(fn_suffix, sizeof(fn_suffix), " (%d/%d) ▶",
                     s_app.selected_font_idx + 1, pp_font_count());
            int val_max_w = c->width - 28 - 272;
            int fn_fixed_w = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, fn_prefix) +
                             pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, fn_suffix);
            char fn_short[PP_MAX_NAME];
            fit_utf8_with_ellipsis(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE,
                                   fe->display_name, val_max_w - fn_fixed_w,
                                   fn_short, sizeof(fn_short));
            snprintf(val, sizeof(val), "%s%s%s", fn_prefix, fn_short, fn_suffix);
        } else if (i == 1) {
            snprintf(label, sizeof(label), "笔画字重");
            snprintf(val, sizeof(val), "%s ⇄", wt_names[st->weight_level & 3]);
        } else if (i == 2) {
            snprintf(label, sizeof(label), "灰阶黑度");
            snprintf(val, sizeof(val), "%s ⇄", ct_names[st->contrast_mode & 3]);
        } else if (i == 3) {
            snprintf(label, sizeof(label), "界面字体");
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.ui_follow_reader_font ? "跟随正文字体" : "固定内置圆体");
        } else {
            snprintf(label, sizeof(label), "页面插图");
            snprintf(val, sizeof(val), "%s ⇄", im_names[s_app.cfg.epub_image_mode % 3]);
        }
    } else {
        if (i == 0) {
            snprintf(label, sizeof(label), "正文字号");
            snprintf(val, sizeof(val), "%u px (24~64 px) ⇄", (unsigned)st->font_size_px);
        } else if (i == 1) {
            snprintf(label, sizeof(label), "汉字字距");
            snprintf(val, sizeof(val), "%+d px ⇄", (int)st->letter_spacing_px);
        } else if (i == 2) {
            snprintf(label, sizeof(label), "正文行距");
            snprintf(val, sizeof(val), "%u.%02ux ⇄", (unsigned)(st->line_height_x100 / 100),
                     (unsigned)(st->line_height_x100 % 100));
        } else if (i == 3) {
            snprintf(label, sizeof(label), "段距与缩进");
            snprintf(val, sizeof(val), "段距 %u.%u em · 首行 %s",
                     (unsigned)(st->para_spacing_x100 / 100U),
                     (unsigned)((st->para_spacing_x100 % 100U) / 10U),
                     st->first_line_indent_2em ? "2 格" : "关闭");
        } else if (c->width > c->height) {
            snprintf(label, sizeof(label), "横屏分栏与底栏");
            snprintf(val, sizeof(val), "%s · 底栏 %s",
                     s_app.cfg.landscape_two_column ? "双栏书页" : "单栏宽幅",
                     st->show_footer ? "显" : "隐");
        } else {
            snprintf(label, sizeof(label), "页边距与底栏");
            snprintf(val, sizeof(val), "边距 %u px · 底栏 %s", (unsigned)st->margin_h_px,
                     st->show_footer ? "显" : "隐");
        }
    }

    if (clear_bg) {
        pp_canvas_fill_rect(c, 16, ry, c->width - 32, row_h, PP_GRAY_WHITE);
    }
    if (s_app.font_focus_row == i) {
        pp_canvas_fill_rect(c, 16, ry + 2, c->width - 32, row_h - 4, PP_GRAY_PAPER_TINT);
        pp_canvas_fill_rect(c, 16, ry + 2, 4, row_h - 4, PP_GRAY_BLACK);
    }
    pp_canvas_hline(c, 20, ry + row_h - 1, c->width - 40, PP_GRAY_LIGHT);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                      28, ry + (row_h - PP_UI_PX_MD) / 2, 232, label);
    int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, val);
    int vx = c->width - 28 - vw;
    if (vx < 272) vx = 272;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                      vx, ry + (row_h - PP_UI_PX_BADGE) / 2, c->width - 28 - vx, val);
}

static void draw_font_panel_presets(pp_canvas_t *c) {
    int preset_h = (c->height < 800) ? 70 : 80;
    int preset_y = c->height - preset_h;
    pp_canvas_fill_rect(c, 0, preset_y, c->width, preset_h, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, preset_y, c->width, PP_GRAY_BLACK);
    int pw = (c->width - 40 - 24) / 3;
    for (int i = 0; i < PP_PRESET_COUNT; ++i) {
        draw_button(c, (pp_rect_t){ (int16_t)(20 + i * (pw + 12)), (int16_t)(preset_y + 10),
                                    (int16_t)pw, (int16_t)(preset_h - 20) },
                    s_app.cfg.presets[i].name, s_app.cfg.active_preset == i);
    }
}

static void draw_font_panel_topbar(pp_canvas_t *c, int top_h) {
    const int btn_h = (c->height < 800) ? 42 : 46;
    const pp_rect_t btn_reset = {
        (int16_t)(c->width - 144 - 128), (int16_t)((top_h - btn_h) / 2), 128, (int16_t)btn_h
    };
    draw_topbar_ex(c, "◀ 应用并返回", NULL, false, btn_reset.w + 64);
    if (s_app.font_focus_row == 5) {
        pp_rect_t btn_back = { 14, (int16_t)((top_h - btn_h) / 2), 212, (int16_t)btn_h };
        draw_button_ex(c, btn_back, "◀ 应用并返回", PP_UI_PX_BADGE, true, false);
    }
    draw_button_ex(c, btn_reset, "恢复默认", PP_UI_PX_BADGE, false, false);
}

static void paint_font_panel_partial(bool repaint_preview, bool repaint_presets, int row_a, int row_b) {
    pp_canvas_t c;
    if (!pp_canvas_begin(&c)) return;
    const int top_h = topbar_height(c.height);
    if (row_a == 5 || row_b == 5) draw_font_panel_topbar(&c, top_h);
    if (repaint_preview) draw_font_preview_box(&c, top_h);
    if (row_a >= 0 && row_a < 5) draw_font_panel_row(&c, top_h, row_a, true);
    if (row_b >= 0 && row_b < 5 && row_b != row_a) draw_font_panel_row(&c, top_h, row_b, true);
    if (repaint_presets) draw_font_panel_presets(&c);
    // 预览窗与焦点行含 16 灰阶纸感底色 (0xE)，走无闪局部 GL16 防止 DU 下 0xE 欠驱缺字。
    // Use non-flashing partial GL16 so 0xE paper-tint preview & focus rows never under-drive in DU.
    pp_canvas_commit(EPD_REFRESH_PARTIAL_GC16);
}

static void render_view_font_settings(pp_canvas_t *c) {
    pp_canvas_clear(c);

    const int top_h = topbar_height(c->height);
    draw_font_panel_topbar(c, top_h);

    draw_font_preview_box(c, top_h);

    // 双页签切换栏
    const int prev_h = (c->height < 800) ? 148 : 264;
    int tab_y  = top_h + 10 + prev_h + 10;
    int tab_h  = (c->height < 800) ? 52 : 60;
    int half_w = (c->width - 40) / 2;
    draw_button(c, (pp_rect_t){ 20, (int16_t)tab_y, (int16_t)half_w, (int16_t)tab_h },
                "1. 字体与黑度", s_app.font_panel_tab == 0);
    draw_button(c, (pp_rect_t){ (int16_t)(20 + half_w), (int16_t)tab_y, (int16_t)half_w, (int16_t)tab_h },
                "2. 间距与预设", s_app.font_panel_tab == 1);

    for (int i = 0; i < 5; ++i) {
        draw_font_panel_row(c, top_h, i, false);
    }

    // 底栏常驻三组快捷预设
    draw_font_panel_presets(c);
    if (s_app.toast_msg[0]) {
        draw_toast_banner(c, top_h + 18);
    }
}

static void render_view_toc(pp_canvas_t *c) {
    pp_canvas_clear(c);
    const int top_h = topbar_height(c->height);
    draw_topbar(c, "◀ 返回正文", "章节目录");

    int n_ch     = pp_book_chapter_count(s_app.doc);
    int footer_h = (c->height < 800) ? 72 : 84;
    int footer_y = c->height - footer_h;
    int per_page = (c->height < 800) ? 4 : 8;
    int row_h    = (footer_y - top_h) / per_page;

    int page        = s_app.toc_focus_idx / per_page;
    int total_pages = (n_ch + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;

    int start  = page * per_page;
    int cur_ch = pp_book_current_chapter_index(s_app.doc);
    for (int r = 0; r < per_page && (start + r) < n_ch; ++r) {
        int idx = start + r;
        const pp_chapter_entry_t *ce = pp_book_get_chapter(s_app.doc, idx);
        if (!ce) continue;
        int ry = top_h + r * row_h;
        if (idx == s_app.toc_focus_idx) {
            pp_canvas_fill_rect(c, 16, ry + 4, c->width - 32, row_h - 8, PP_GRAY_PAPER_TINT);
            pp_canvas_fill_rect(c, 16, ry + 4, 4, row_h - 8, PP_GRAY_BLACK);
        }
        pp_canvas_hline(c, 24, ry + row_h - 1, c->width - 48, PP_GRAY_LIGHT);
        char line[PP_MAX_NAME + 8];
        snprintf(line, sizeof(line), "%s%s", idx == cur_ch ? "▶ " : "", ce->title);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, idx == cur_ch ? 1 : 0, 2,
                          PP_GRAY_BLACK, 32, ry + (row_h - PP_UI_PX_MD) / 2, c->width - 136, line);
        char pct[16];
        snprintf(pct, sizeof(pct), "%u%%", (unsigned)ce->pct_mark);
        int mw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pct);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          c->width - 28 - mw, ry + (row_h - PP_UI_PX_FOOTER) / 2, 80, pct);
    }

    pp_canvas_fill_rect(c, 0, footer_y, c->width, footer_h, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);

    int py = footer_y + 12;
    int ph = footer_h - 24;
    draw_button_ex(c, (pp_rect_t){ 20, (int16_t)py, 168, (int16_t)ph },
                   "◀ 上一页", PP_UI_PX_BADGE, false, page <= 0);
    char info[64];
    snprintf(info, sizeof(info), "第 %d / %d 页 (%d 章)", page + 1, total_pages, n_ch);
    int iw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, info);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      (c->width - iw) / 2, footer_y + (footer_h - PP_UI_PX_FOOTER) / 2, iw + 10, info);
    draw_button_ex(c, (pp_rect_t){ (int16_t)(c->width - 20 - 168), (int16_t)py, 168, (int16_t)ph },
                   "下一页 ▶", PP_UI_PX_BADGE, false, page + 1 >= total_pages);
}

static const char *const k_search_kb_rows[4] = {
    "1234567890",
    "QWERTYUIOP",
    "ASDFGHJKL",
    "ZXCVBNM",
};

typedef struct {
    int top_h;
    int query_y;
    int query_h;
    int list_y;
    int list_h;
    int kb_y;
    int kb_row_h;
    int per_page;
    int pager_y;
    int pager_h;
    pp_rect_t btn_bksp;
    pp_rect_t btn_clear;
    pp_rect_t btn_space;
    pp_rect_t btn_prev;
    pp_rect_t btn_next;
    pp_rect_t btn_prev_hits;
    pp_rect_t btn_next_hits;
    pp_rect_t btn_go;
} chapter_search_layout_t;

static void compute_chapter_search_layout(uint16_t cw, uint16_t ch, chapter_search_layout_t *L) {
    memset(L, 0, sizeof(*L));
    bool landscape = (ch < 800);
    L->top_h    = topbar_height(ch);
    L->query_y  = L->top_h + 10;
    L->query_h  = landscape ? 50 : 60;
    L->kb_row_h = landscape ? 48 : 66;
    int kb_total_h = L->kb_row_h * 5 + 32;
    L->kb_y     = ch - kb_total_h;
    L->per_page = landscape ? 3 : 5;
    bool need_pager = s_app.search_hit_count > L->per_page;
    L->pager_h  = need_pager ? (landscape ? 40 : 48) : 0;
    L->pager_y  = need_pager ? (L->kb_y - L->pager_h - 10) : (L->kb_y - 8);
    L->list_y   = L->query_y + L->query_h + 10;
    L->list_h   = L->pager_y - L->list_y - 8;

    const int bw = 88;
    L->btn_clear = (pp_rect_t){ (int16_t)(cw - 20 - bw), (int16_t)L->query_y, (int16_t)bw, (int16_t)L->query_h };
    L->btn_bksp  = (pp_rect_t){ (int16_t)(L->btn_clear.x - 8 - bw), (int16_t)L->query_y, (int16_t)bw, (int16_t)L->query_h };
    if (need_pager) {
        int pbw = (cw < 800) ? 112 : 148;
        L->btn_prev_hits = (pp_rect_t){ 20, (int16_t)L->pager_y, (int16_t)pbw, (int16_t)L->pager_h };
        L->btn_next_hits = (pp_rect_t){ (int16_t)(cw - 20 - pbw), (int16_t)L->pager_y, (int16_t)pbw, (int16_t)L->pager_h };
    }

    int r4y = L->kb_y + 4 * (L->kb_row_h + 6);
    int nav_w = 72;
    int gap = 8;
    int avail = cw - 40 - nav_w * 2 - gap * 3;
    int sp_w = avail / 2;
    int go_w = avail - sp_w;
    L->btn_space = (pp_rect_t){ 20, (int16_t)r4y, (int16_t)sp_w, (int16_t)L->kb_row_h };
    L->btn_prev  = (pp_rect_t){ (int16_t)(L->btn_space.x + sp_w + gap), (int16_t)r4y,
                                (int16_t)nav_w, (int16_t)L->kb_row_h };
    L->btn_next  = (pp_rect_t){ (int16_t)(L->btn_prev.x + nav_w + gap), (int16_t)r4y,
                                (int16_t)nav_w, (int16_t)L->kb_row_h };
    L->btn_go    = (pp_rect_t){ (int16_t)(L->btn_next.x + nav_w + gap), (int16_t)r4y,
                                (int16_t)go_w, (int16_t)L->kb_row_h };
}

static void run_chapter_search(void) {
    s_app.search_hit_count = 0;
    s_app.search_hit_page  = 0;
    s_app.search_focus_idx = 0;
    if (s_app.doc && s_app.search_query[0]) {
        s_app.search_hit_count = pp_book_search_chapter(s_app.doc, s_app.search_query,
                                                        s_app.search_hits, 16);
    }
}

static void render_view_chapter_search(pp_canvas_t *c) {
    pp_canvas_clear(c);
    chapter_search_layout_t L;
    compute_chapter_search_layout(c->width, c->height, &L);

    char badge[32];
    snprintf(badge, sizeof(badge), "命中 %d 处", s_app.search_hit_count);
    draw_topbar(c, "◀ 返回阅读", s_app.search_query[0] ? badge : "本章搜索");

    int qbox_w = L.btn_bksp.x - 28;
    pp_canvas_fill_rect(c, 20, L.query_y, qbox_w, L.query_h, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, 20, L.query_y, qbox_w, L.query_h, 2, PP_GRAY_BLACK);
    const char *qdisp = s_app.search_query[0] ? s_app.search_query
                                              : "点按键盘输入英文/数字，或长按正文点「搜本章」…";
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, s_app.search_query[0] ? 1 : 0, 2,
                      s_app.search_query[0] ? PP_GRAY_BLACK : PP_GRAY_DARK,
                      34, L.query_y + (L.query_h - PP_UI_PX_BADGE) / 2, qbox_w - 24, qdisp);
    draw_button_ex(c, L.btn_bksp,  "退格", PP_UI_PX_FOOTER, false, s_app.search_query[0] == '\0');
    draw_button_ex(c, L.btn_clear, "清空", PP_UI_PX_FOOTER, false, s_app.search_query[0] == '\0');

    if (!s_app.search_query[0]) {
        const char *tip = "在本章已载入文本内做零等待内存检索，点选命中片段直接跳转（支持撤回）";
        (void)draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                           32, L.list_y + 24, c->width - 64, L.list_h - 32, 34, tip);
    } else if (s_app.search_hit_count == 0) {
        const char *none = "本章未找到匹配内容，可尝试调整关键词";
        int nw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, none);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                          (c->width - (nw < c->width - 48 ? nw : c->width - 48)) / 2,
                          L.list_y + L.list_h / 2 - 16, c->width - 48, none);
    } else {
        int row_h = L.list_h / L.per_page;
        int start = s_app.search_hit_page * L.per_page;
        for (int r = 0; r < L.per_page && (start + r) < s_app.search_hit_count; ++r) {
            int idx = start + r;
            int ry  = L.list_y + r * row_h;
            if (idx == s_app.search_focus_idx) {
                pp_canvas_fill_rect(c, 16, ry + 2, c->width - 32, row_h - 4, PP_GRAY_PAPER_TINT);
                pp_canvas_fill_rect(c, 16, ry + 2, 4, row_h - 4, PP_GRAY_BLACK);
            }
            pp_canvas_hline(c, 20, ry + row_h - 1, c->width - 40, PP_GRAY_LIGHT);
            char line[120];
            snprintf(line, sizeof(line), "%d. %s", idx + 1, s_app.search_hits[idx].snippet);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_BLACK,
                              28, ry + (row_h - PP_UI_PX_FOOTER) / 2, c->width - 56, line);
        }
    }

    if (L.pager_h > 0) {
        int total_pg = (s_app.search_hit_count + L.per_page - 1) / L.per_page;
        draw_button_ex(c, L.btn_prev_hits, "◀ 上页", PP_UI_PX_FOOTER, false,
                       s_app.search_hit_page <= 0);
        draw_button_ex(c, L.btn_next_hits, "下页 ▶", PP_UI_PX_FOOTER, false,
                       s_app.search_hit_page + 1 >= total_pg);
        char pinfo[32];
        snprintf(pinfo, sizeof(pinfo), "第 %d / %d 页", s_app.search_hit_page + 1, total_pg);
        int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pinfo);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          (c->width - pw) / 2, L.pager_y + (L.pager_h - PP_UI_PX_FOOTER) / 2,
                          pw + 8, pinfo);
    }

    pp_canvas_hline(c, 0, L.kb_y - 6, c->width, PP_GRAY_BLACK);
    for (int r = 0; r < 4; ++r) {
        const char *row_str = k_search_kb_rows[r];
        int n = (int)strlen(row_str);
        int gap = 5;
        int kw = (c->width - 40 - gap * (n - 1)) / n;
        int total_w = kw * n + gap * (n - 1);
        int x0 = (c->width - total_w) / 2;
        int ky = L.kb_y + r * (L.kb_row_h + 6);
        for (int k = 0; k < n; ++k) {
            char ch_s[2] = { row_str[k], '\0' };
            draw_button_ex(c, (pp_rect_t){ (int16_t)(x0 + k * (kw + gap)), (int16_t)ky,
                                           (int16_t)kw, (int16_t)L.kb_row_h },
                           ch_s, PP_UI_PX_BADGE, false, false);
        }
    }
    int total_hit_pages = (s_app.search_hit_count + L.per_page - 1) / L.per_page;
    if (total_hit_pages < 1) total_hit_pages = 1;
    draw_button_ex(c, L.btn_space, "空格", PP_UI_PX_BADGE, false, false);
    draw_button_ex(c, L.btn_prev,  "◀", PP_UI_PX_BADGE, false, s_app.search_hit_page <= 0);
    draw_button_ex(c, L.btn_next,  "▶", PP_UI_PX_BADGE, false, s_app.search_hit_page + 1 >= total_hit_pages);
    draw_button_ex(c, L.btn_go,    "检索本章", PP_UI_PX_BADGE, true, false);
}

static void render_view_reading_stats(pp_canvas_t *c) {
    pp_canvas_clear(c);
    const int top_h = topbar_height(c->height);
    draw_topbar(c, s_app.stats_return_view == PP_VIEW_READER ? "◀ 返回正文" : "◀ 返回书架",
                "阅读数据");

    int tab_y  = top_h + 10;
    int tab_h  = 56;
    int half_w = (c->width - 40) / 2;
    draw_button(c, (pp_rect_t){ 20, (int16_t)tab_y, (int16_t)half_w, (int16_t)tab_h },
                "1. 阅读与热力图", s_app.stats_tab == 0);
    char tab2_lbl[48];
    snprintf(tab2_lbl, sizeof(tab2_lbl), "2. 金句摘录簿 (%d)", s_app.excerpt_count);
    draw_button(c, (pp_rect_t){ (int16_t)(20 + half_w), (int16_t)tab_y, (int16_t)half_w, (int16_t)tab_h },
                tab2_lbl, s_app.stats_tab == 1);

    int footer_h = (c->height < 800) ? 72 : 80;
    int footer_y = c->height - footer_h;

    if (s_app.stats_tab == 0) {
        const pp_stats_overview_t *st = &s_app.stats_ov;
        int cur_y = tab_y + tab_h + 12;

        // 顶部 4 组核心指标卡片（竖屏 2×2，横屏 1×4）
        char m_titles[4][24] = { "今日阅读", "累计时长", "连续打卡", "藏书与金句" };
        char m_vals[4][64];
        if (st->today_read_sec == 0U) {
            snprintf(m_vals[0], sizeof(m_vals[0]), "0 分 · %u 页", (unsigned)st->today_pages);
        } else if (st->today_read_sec < 60U) {
            snprintf(m_vals[0], sizeof(m_vals[0]), "<1 分 · %u 页", (unsigned)st->today_pages);
        } else {
            snprintf(m_vals[0], sizeof(m_vals[0]), "%u 分 · %u 页",
                     (unsigned)(st->today_read_sec / 60U), (unsigned)st->today_pages);
        }
        if (st->total_read_sec == 0U) {
            snprintf(m_vals[1], sizeof(m_vals[1]), "0 分钟");
        } else if (st->total_read_sec < 60U) {
            snprintf(m_vals[1], sizeof(m_vals[1]), "<1 分钟");
        } else {
            snprintf(m_vals[1], sizeof(m_vals[1]), "%u 小时 %u 分",
                     (unsigned)(st->total_read_sec / 3600U), (unsigned)((st->total_read_sec % 3600U) / 60U));
        }
        snprintf(m_vals[2], sizeof(m_vals[2]), "%u 天 (最长 %u 天)",
                 (unsigned)st->current_streak, (unsigned)st->longest_streak);
        snprintf(m_vals[3], sizeof(m_vals[3]), "在读 %u · 完 %u · %u 句",
                 (unsigned)st->books_reading, (unsigned)st->books_finished, (unsigned)st->total_excerpts);

        if (c->height < 800) {
            int cw4 = (c->width - 40 - 12 * 3) / 4;
            for (int i = 0; i < 4; ++i) {
                int cx = 20 + i * (cw4 + 12);
                pp_canvas_fill_rect(c, cx, cur_y, cw4, 82, PP_GRAY_PAPER_TINT);
                pp_canvas_stroke_rect(c, cx, cur_y, cw4, 82, 1, PP_GRAY_BLACK);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                  cx + 12, cur_y + 10, cw4 - 20, m_titles[i]);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                                  cx + 12, cur_y + 42, cw4 - 20, m_vals[i]);
            }
            cur_y += 92;
        } else {
            int cw2 = (c->width - 40 - 12) / 2;
            for (int i = 0; i < 4; ++i) {
                int cx = 20 + (i % 2) * (cw2 + 12);
                int cy = cur_y + (i / 2) * 94;
                pp_canvas_fill_rect(c, cx, cy, cw2, 84, PP_GRAY_PAPER_TINT);
                pp_canvas_stroke_rect(c, cx, cy, cw2, 84, 1, PP_GRAY_BLACK);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                  cx + 14, cy + 10, cw2 - 24, m_titles[i]);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                                  cx + 14, cy + 44, cw2 - 24, m_vals[i]);
            }
            cur_y += 196;
        }

        // 近 26 周（182 天）5 阶灰阶墨水屏阅读热力图
        int hm_h = (c->height < 800) ? 204 : 284;
        pp_store_draw_heatmap_box(c, 20, cur_y, c->width - 40, hm_h, st);
        cur_y += hm_h + 14;

        // 最近在读书籍进度与时长明细
        if (cur_y + 46 < footer_y) {
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 2, PP_GRAY_BLACK,
                              24, cur_y, c->width - 48, "最近阅读记录 (TF 卡 /ReadingData/progress.tsv)");
            cur_y += 34;
            int max_rows = (footer_y - cur_y) / 60;
            if (max_rows > (int)st->recent_book_count) max_rows = (int)st->recent_book_count;
            for (int i = 0; i < max_rows; ++i) {
                const pp_book_record_t *br = &st->recent_books[i];
                int ry = cur_y + i * 60;
                pp_canvas_hline(c, 20, ry + 58, c->width - 40, PP_GRAY_LIGHT);
                char br_meta[64];
                if (br->total_read_sec == 0U) {
                    snprintf(br_meta, sizeof(br_meta), "已读 %u%% · 0 分钟", (unsigned)br->progress_pct);
                } else if (br->total_read_sec < 60U) {
                    snprintf(br_meta, sizeof(br_meta), "已读 %u%% · <1 分钟", (unsigned)br->progress_pct);
                } else {
                    snprintf(br_meta, sizeof(br_meta), "已读 %u%% · %u 分钟",
                             (unsigned)br->progress_pct, (unsigned)(br->total_read_sec / 60U));
                }
                int bmw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, br_meta);
                int mx_r = c->width - 24 - bmw;
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                  mx_r, ry + 18, bmw + 8, br_meta);
                char bl[PP_MAX_NAME + 24];
                snprintf(bl, sizeof(bl), "[%s] %s", br->format[0] ? br->format : "BOOK", br->title);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_BLACK,
                                  24, ry + 15, mx_r - 36, bl);
            }
        }

        pp_canvas_fill_rect(c, 0, footer_y, c->width, footer_h, PP_GRAY_WHITE);
        pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          20, footer_y + (footer_h - PP_UI_PX_FOOTER) / 2, c->width - 336,
                          "开放规范：/ReadingData/");
        bool is_hm_sleep = (s_app.cfg.sleep_screen_style == PP_SLEEP_READING_HEATMAP);
        draw_button_ex(c, (pp_rect_t){ (int16_t)(c->width - 296), (int16_t)(footer_y + 12), 276, (int16_t)(footer_h - 24) },
                       is_hm_sleep ? "✓ 已设为休眠锁屏" : "设为休眠锁屏热力图",
                       PP_UI_PX_BADGE, is_hm_sleep, false);
        if (s_app.toast_msg[0]) draw_toast_banner(c, footer_y - 48);
        return;
    }

    // 页签 2：金句摘录簿（支持一键跳回原文位置与删除）
    int per_page    = (c->height < 800) ? 2 : 4;
    int total_pages = (s_app.excerpt_count + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;
    if (s_app.excerpt_page >= total_pages) s_app.excerpt_page = total_pages - 1;
    if (s_app.excerpt_page < 0) s_app.excerpt_page = 0;

    if (s_app.excerpt_count <= 0) {
        draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                                     48, c->height / 2 - 48, c->width - 96, 120, 40,
                                     "暂无金句摘录。可在阅读页点【摘录】或长按正文切换「摘录此句」收藏喜欢的段落。");
    } else {
        int list_top = tab_y + tab_h + 12;
        int card_h   = (footer_y - list_top - 10 * per_page) / per_page;
        int start    = s_app.excerpt_page * per_page;
        if (s_app.excerpt_focus_idx < 0 || s_app.excerpt_focus_idx >= s_app.excerpt_count) {
            s_app.excerpt_focus_idx = start;
        }
        for (int r = 0; r < per_page && (start + r) < s_app.excerpt_count; ++r) {
            int idx = start + r;
            bool is_focused = (idx == s_app.excerpt_focus_idx);
            const pp_excerpt_t *ex = &s_app.excerpt_list[idx];
            int cy = list_top + r * (card_h + 10);
            pp_canvas_fill_rect(c, 20, cy, c->width - 40, card_h, PP_GRAY_PAPER_TINT);
            pp_canvas_stroke_rect(c, 20, cy, c->width - 40, card_h, is_focused ? 2 : 1, PP_GRAY_BLACK);
            if (is_focused) {
                pp_canvas_fill_rect(c, 20, cy, 4, card_h, PP_GRAY_BLACK);
            }

            draw_button_ex(c, (pp_rect_t){ (int16_t)(c->width - 216), (int16_t)(cy + 8), 100, 40 },
                           "跳原文", PP_UI_PX_FOOTER, is_focused, false);
            draw_button_ex(c, (pp_rect_t){ (int16_t)(c->width - 108), (int16_t)(cy + 8), 80, 40 },
                           "删除", PP_UI_PX_FOOTER, false, false);

            char hdr[200];
            snprintf(hdr, sizeof(hdr), "《%s》 · %s (%u%%)",
                     ex->title[0] ? ex->title : "藏书",
                     ex->chapter[0] ? ex->chapter : "正文",
                     (unsigned)ex->progress_pct);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 2, PP_GRAY_DARK,
                              32, cy + 14, c->width - 260, hdr);

            draw_wrapped_ui_paragraph(c, PP_FONT_ROLE_BODY, PP_UI_PX_BADGE,
                                      32, cy + 56, c->width - 64, card_h - 64, 36, ex->text);
        }
    }

    pp_canvas_fill_rect(c, 0, footer_y, c->width, footer_h, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, footer_y, c->width, PP_GRAY_BLACK);
    int py = footer_y + 12;
    int ph = footer_h - 24;
    draw_button_ex(c, (pp_rect_t){ 20, (int16_t)py, 168, (int16_t)ph },
                   "◀ 上一页", PP_UI_PX_BADGE, false, s_app.excerpt_page <= 0);
    char pg_lbl[64];
    snprintf(pg_lbl, sizeof(pg_lbl), "第 %d / %d 页 (%d 条)",
             s_app.excerpt_page + 1, total_pages, s_app.excerpt_count);
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, pg_lbl);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      (c->width - pw) / 2, footer_y + (footer_h - PP_UI_PX_FOOTER) / 2, pw + 8, pg_lbl);
    draw_button_ex(c, (pp_rect_t){ (int16_t)(c->width - 20 - 168), (int16_t)py, 168, (int16_t)ph },
                   "下一页 ▶", PP_UI_PX_BADGE, false, s_app.excerpt_page + 1 >= total_pages);
    if (s_app.toast_msg[0]) draw_toast_banner(c, footer_y - 48);
}

static void draw_settings_row(pp_canvas_t *c, const settings_layout_t *S, int i, bool clear_bg) {
    if (i < 0 || i >= 6) return;
    const bool landscape = (c->height < 800);
    static const char *cjk_names[3] = { "禁则 + 标点挤压 + 断行重接", "仅避头尾禁则", "原样输出" };
    static const char *sleep_names[PP_SLEEP_STYLE_COUNT] = {
        "定格当前阅读页", "极简线装书封", "诗词节气", "自定义透明 PNG",
        "26 周阅读热力图", "黑底竖排大字", "卡内壁纸轮播"
    };
    static const char *sleep_power_names[PP_SLEEP_POWER_MODE_COUNT] = {
        "两级阶梯 (30分转断电)", "快速睡眠 (秒醒回原页)", "深度关机 (零功耗冷启)"
    };
    static const char *titles_p0[6] = {
        "1. 文件传输与管理",
        "2. 全刷清残影频率",
        "3. 中文排版增强",
        "4. 自动休眠时长",
        "5. 休眠锁屏画面",
        "6. 重看引导与维护固件",
    };
    static const char *titles_p1[6] = {
        "1. 深色反色模式",
        "2. 灰阶刷新波形",
        "3. 锁屏休眠策略",
        "4. 开屏水墨过渡",
        "5. 侧边电源键翻页",
        "6. 锁屏与封面缓存",
    };
    static const char *titles_p2[6] = {
        "1. 自动横竖屏旋转",
        "2. 充电指示灯",
        "3. 传书配对码保护",
        "4. 漫画默认翻页",
        "5. 本地时钟时区",
        "6. 恢复默认偏好",
    };

    const int ry = S->top_h + i * S->row_h;
    if (clear_bg) {
        pp_canvas_fill_rect(c, 16, ry, c->width - 32, S->row_h, PP_GRAY_WHITE);
    }
    if (s_app.setting_focus_idx == i) {
        pp_canvas_fill_rect(c, 16, ry + 3, c->width - 32, S->row_h - 6, PP_GRAY_PAPER_TINT);
        pp_canvas_fill_rect(c, 16, ry + 3, 4, S->row_h - 6, PP_GRAY_BLACK);
    }
    pp_canvas_hline(c, 20, ry + S->row_h - 1, c->width - 40, PP_GRAY_LIGHT);

    // 统一所有设置项主标题为标准字重 (weight=0)，修复原第 1/6 项额外加粗不一致问题。
    // Use uniform regular weight (0) for all settings row titles so items 1 & 6 match items 2..5.
    if (s_app.setting_page == 0) {
        if (i == 0) {
            if (landscape) {
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                                  30, ry + (S->row_h - PP_UI_PX_MD) / 2, S->row0_wifi.x - 44, titles_p0[0]);
            } else {
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                                  30, ry + 24, c->width - 210, titles_p0[0]);
                const char *sd_st = hal_storage_is_mounted() ? "TF 卡已挂载" : "未检测到 TF 卡";
                int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, sd_st);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                  c->width - 30 - sw, ry + 28, sw + 6, sd_st);
            }
            draw_button(c, S->row0_wifi, "手机扫码传书", false);
            draw_button(c, S->row0_usb,  "USB U 盘模式", false);
            return;
        }

        if (i == 5) {
            int v_abs = s_app.vcom_mv < 0 ? -s_app.vcom_mv : (s_app.vcom_mv > 0 ? s_app.vcom_mv : 1620);
            char vcom_str[40];
            snprintf(vcom_str, sizeof(vcom_str), "VCOM -%d.%02d V", v_abs / 1000, (v_abs % 1000) / 10);
            if (landscape) {
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                                  30, ry + 14, S->row5_guide.x - 44, titles_p0[5]);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                  30, ry + 54, S->row5_guide.x - 44, vcom_str);
            } else {
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                                  30, ry + 24, c->width - 220, titles_p0[5]);
                int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, vcom_str);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                  c->width - 30 - vw, ry + 28, vw + 6, vcom_str);
            }
            draw_button(c, S->row5_guide, "重看上手导览", false);
            draw_button(c, S->row5_ota,   "本地离线升级", false);
            return;
        }
    }

    const char *title = (s_app.setting_page == 0) ? titles_p0[i]
                      : (s_app.setting_page == 1) ? titles_p1[i]
                                                  : titles_p2[i];
    char val[72] = { 0 };
    if (s_app.setting_page == 0) {
        if (i == 1) {
            if (s_app.cfg.gc16_every_n_pages == 0) snprintf(val, sizeof(val), "仅换章全刷 ⇄");
            else snprintf(val, sizeof(val), "每 %u 页 ⇄", (unsigned)s_app.cfg.gc16_every_n_pages);
        } else if (i == 2) {
            snprintf(val, sizeof(val), "%s ⇄", cjk_names[s_app.cfg.cjk_enhance_mode % 3]);
        } else if (i == 3) {
            if (s_app.cfg.sleep_timeout_min == 0) snprintf(val, sizeof(val), "关闭 ⇄");
            else snprintf(val, sizeof(val), "%u 分钟 ⇄", (unsigned)s_app.cfg.sleep_timeout_min);
        } else if (i == 4) {
            snprintf(val, sizeof(val), "%s ⇄", sleep_names[s_app.cfg.sleep_screen_style % PP_SLEEP_STYLE_COUNT]);
        }
    } else if (s_app.setting_page == 1) {
        if (i == 0) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.dark_mode ? "开启（夜间反色）" : "关闭（纸白底）");
        } else if (i == 1) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.gray8_fast_mode ? "8 级速刷 (360ms)" : "16 级精细 (430ms)");
        } else if (i == 2) {
            snprintf(val, sizeof(val), "%s ⇄",
                     sleep_power_names[s_app.cfg.sleep_power_mode % PP_SLEEP_POWER_MODE_COUNT]);
        } else if (i == 3) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.boot_anim_enabled ? "开启（墨韵过渡）" : "关闭（极速直达）");
        } else if (i == 4) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.power_key_page_turn ? "阅读时短按翻下一页" : "短按直接锁屏");
        } else if (i == 5) {
            snprintf(val, sizeof(val), "轻触清理缓存 ▶");
        }
    } else {
        if (i == 0) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.auto_rotate ? "开启（1.5s 防抖）" : "关闭（零耗电）");
        } else if (i == 1) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.charge_led_enabled ? "开启（充电亮灯）" : "关闭（夜间熄灯）");
        } else if (i == 2) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.wifi_pin_required ? "开启（6位随机码）" : "关闭（居家直连）");
        } else if (i == 3) {
            snprintf(val, sizeof(val), "%s ⇄", s_app.cfg.cbz_rtl_manga ? "日漫左翻 (RTL)" : "常规右翻 (LTR)");
        } else if (i == 4) {
            int tz = (int)s_app.cfg.tz_offset_min;
            char sign = tz >= 0 ? '+' : '-';
            int abs_tz = tz >= 0 ? tz : -tz;
            snprintf(val, sizeof(val), "UTC%c%02d:%02d ⇄", sign, abs_tz / 60, abs_tz % 60);
        } else if (i == 5) {
            snprintf(val, sizeof(val), "%s", s_app.reset_prefs_armed ? "再点确认重置！" : "轻触恢复默认 ▶");
        }
    }

    if (landscape) {
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                          30, ry + (S->row_h - PP_UI_PX_MD) / 2, 340, title);
        int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, val);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                          c->width - 30 - vw, ry + (S->row_h - PP_UI_PX_BADGE) / 2, vw + 8, val);
    } else {
        // 竖屏 180px 行高上下分排，彻底消除长选项碰撞与截断。
        // Portrait 180px rows stack title and right-aligned value cleanly with zero collision.
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 0, 2, PP_GRAY_BLACK,
                          30, ry + 34, c->width - 60, title);
        int vw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, val);
        int vx = c->width - 30 - vw;
        if (vx < 44) vx = 44;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_DARK,
                          vx, ry + 102, c->width - 30 - vx, val);
    }
}

static void draw_settings_footer(pp_canvas_t *c, const settings_layout_t *S) {
    const bool landscape = (c->height < 800);
    pp_canvas_fill_rect(c, 0, S->footer_y, c->width, S->footer_h, PP_GRAY_WHITE);
    pp_canvas_hline(c, 0, S->footer_y, c->width, PP_GRAY_BLACK);
    if (s_app.toast_msg[0]) {
        draw_toast_banner(c, S->footer_y + (S->footer_h - 40) / 2);
    } else {
        const char *foot_info = landscape
                                    ? "小纸 Pico · " PP_FW_NAME_FULL " " PP_FW_VERSION " ｜ 射频：已关断 (0 mA)"
                                    : "墨简 " PP_FW_VERSION " ｜ 射频：已关断 (0 mA)";
        int foot_max_w = S->btn_credits.x - 36;
        if (foot_max_w < 120) foot_max_w = 120;
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          24, S->footer_y + (S->footer_h - PP_UI_PX_FOOTER) / 2, foot_max_w, foot_info);
        draw_button_ex(c, S->btn_credits, "开源致谢", PP_UI_PX_FOOTER, s_app.setting_focus_idx == 6, false);
    }
}

static void draw_settings_topbar(pp_canvas_t *c, const settings_layout_t *S) {
    const char *back_lbl = s_app.settings_return_view == PP_VIEW_READER ? "◀ 返回正文" : "◀ 返回书架";
    draw_topbar_ex(c, back_lbl, NULL, false, S->btn_page_tab.w + 24);
    if (s_app.setting_focus_idx == 7) {
        int bh = (c->height < 800) ? 42 : 46;
        pp_rect_t btn_back = { 14, (int16_t)((S->top_h - bh) / 2), 186, (int16_t)bh };
        draw_button_ex(c, btn_back, back_lbl, PP_UI_PX_BADGE, true, false);
    }
    const char *tab_lbl = (s_app.setting_page == 0) ? "基础 1/3 ⇄"
                        : (s_app.setting_page == 1) ? "显示 2/3 ⇄"
                                                    : "设备 3/3 ⇄";
    draw_button_ex(c, S->btn_page_tab, tab_lbl, PP_UI_PX_BADGE, s_app.setting_page != 0, false);
}

static void paint_settings_rows_partial_ex(int row_a, int row_b, int row_c, bool with_footer) {
    pp_canvas_t c;
    if (!pp_canvas_begin(&c)) return;
    settings_layout_t S;
    compute_settings_layout(c.width, c.height, &S);
    int rows[3] = { row_a, row_b, row_c };
    bool drawn_footer = false;
    bool drawn_topbar = false;
    for (int i = 0; i < 3; ++i) {
        int r = rows[i];
        if (r < 0) continue;
        bool dup = false;
        for (int j = 0; j < i; ++j) if (rows[j] == r) { dup = true; break; }
        if (dup) continue;
        if (r < 6) draw_settings_row(&c, &S, r, true);
        else if (r == 6 && !drawn_footer) { draw_settings_footer(&c, &S); drawn_footer = true; }
        else if (r == 7 && !drawn_topbar) { draw_settings_topbar(&c, &S); drawn_topbar = true; }
    }
    if (with_footer && !drawn_footer) {
        draw_settings_footer(&c, &S);
    }
    // 设置焦点行使用 0xE 纸感底色与 0x3 深灰选项值，改走无闪局部 GL16 杜绝 DU 连续切换时欠驱空白/缺字。
    // Settings focus rows use 0xE paper tint and 0x3 dark-gray values; commit via non-flashing partial GL16
    // to eliminate DU under-drive blanking when cycling multi-option items such as Sleep Screen Style.
    pp_canvas_commit(EPD_REFRESH_PARTIAL_GC16);
}

static void paint_settings_rows_partial(int row_a, int row_b) {
    paint_settings_rows_partial_ex(row_a, row_b, -1, false);
}

static void render_view_settings(pp_canvas_t *c) {
    pp_canvas_clear(c);

    settings_layout_t S;
    compute_settings_layout(c->width, c->height, &S);
    draw_settings_topbar(c, &S);

    for (int i = 0; i < 6; ++i) {
        draw_settings_row(c, &S, i, false);
    }

    draw_settings_footer(c, &S);
}

static void render_view_wifi_transfer(pp_canvas_t *c) {
    pp_canvas_clear(c);
    const int top_h = topbar_height(c->height);
    char rem[48];
    snprintf(rem, sizeof(rem), "%02u:%02u 自关",
             (unsigned)(s_app.wifi_remain_sec / 60U), (unsigned)(s_app.wifi_remain_sec % 60U));
    draw_topbar(c, "◀ 关闭 Wi-Fi", rem);

    const char *sub = "手机扫码 · 传书 / 传字体 / 传壁纸 / 管目录";
    int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, sub);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                      (c->width - (sw < c->width - 40 ? sw : c->width - 40)) / 2,
                      top_h + 18, c->width - 40, sub);

    int qr_size = (c->height < 800) ? 200 : 256;
    int qr_y    = (c->height < 800) ? (top_h + 58) : (top_h + 76);

    // 二维码结构体统一在 PSRAM 临时分配，避免占用 ESP32 主任务栈。
    // Allocate pp_qrcode_t off the stack in PSRAM to protect the ESP32 main task stack.
    pp_qrcode_t *qr = (pp_qrcode_t *)hal_psram_alloc(sizeof(pp_qrcode_t));
    if (qr) {
        if (s_app.wifi_is_sta) {
            if (pp_qrcode_encode_text(s_app.wifi_url, qr)) {
                int qx = (c->width - qr_size) / 2;
                pp_canvas_draw_qrcode(c, qx, qr_y, qr_size, qr, true);
                int uw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, s_app.wifi_url);
                pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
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
            int gap = 40;
            int x1 = (c->width - qr_size * 2 - gap) / 2;
            int x2 = x1 + qr_size + gap;
            if (pp_qrcode_encode_text(wifi_payload, qr)) {
                pp_canvas_draw_qrcode(c, x1, qr_y, qr_size, qr, true);
            }
            if (pp_qrcode_encode_text(s_app.wifi_url, qr)) {
                pp_canvas_draw_qrcode(c, x2, qr_y, qr_size, qr, true);
            }
            char l1[96], l2[96];
            snprintf(l1, sizeof(l1), "① 连热点 %s", s_app.wifi_ssid);
            snprintf(l2, sizeof(l2), "② 打开 %s", s_app.wifi_url);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 2, PP_GRAY_BLACK,
                              x1, qr_y + qr_size + 12, qr_size + 16, l1);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 2, PP_GRAY_BLACK,
                              x2, qr_y + qr_size + 12, qr_size + 16, l2);
        }
        hal_psram_free(qr);
    }

    int card_y = qr_y + qr_size + 58;
    int card_h = (c->height < 800) ? 124 : 168;
    pp_canvas_fill_rect(c, 28, card_y, c->width - 56, card_h, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, 28, card_y, c->width - 56, card_h, 1, PP_GRAY_BLACK);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_BLACK,
                      44, card_y + 14, c->width - 88, s_app.wifi_status_line);
    char meta_line[192];
    if (s_app.cfg.wifi_pin_required && s_app.wifi_pin[0]) {
        if (s_app.wifi_is_sta) {
            snprintf(meta_line, sizeof(meta_line),
                     "配对码：%s（写操作校验） · 局域网别名：http://picopure.local", s_app.wifi_pin);
        } else {
            snprintf(meta_line, sizeof(meta_line),
                     "热点密码：%s · 会话配对码：%s（上传/升级/剪藏时验证）",
                     s_app.wifi_pwd[0] ? s_app.wifi_pwd : "无", s_app.wifi_pin);
        }
    } else if (s_app.wifi_is_sta) {
        snprintf(meta_line, sizeof(meta_line),
                 "局域网别名：http://picopure.local · 打开网页自动同步设备时钟");
    } else {
        snprintf(meta_line, sizeof(meta_line),
                 "热点密码：%s · 支持电脑/手机传书、字体、词典、壁纸与无线 OTA 升级",
                 s_app.wifi_pwd[0] ? s_app.wifi_pwd : "无");
    }
    draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                                 44, card_y + 56, c->width - 88, card_h - 64, 34, meta_line);

    draw_button(c, (pp_rect_t){ 48, (int16_t)(c->height - 102), (int16_t)(c->width - 96), 70 },
                "结束无线传书并切断射频 (KEY2)", true);
}

static void render_view_usb_msc(pp_canvas_t *c) {
    pp_canvas_clear(c);
    draw_topbar(c, "◀ 退出 USB U 盘模式", NULL);

    int cy = c->height / 2 - 140;
    const char *h1 = "电脑端已挂载 MicroSD 卡盘符";
    int w1 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, h1);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 2, PP_GRAY_BLACK,
                      (c->width - (w1 < c->width - 48 ? w1 : c->width - 48)) / 2, cy, c->width - 48, h1);

    draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                                 48, cy + 66, c->width - 96, 120, 40,
                                 "支持 TXT / EPUB / MD / MOBI / FB2 / CBZ / HTML / RTF 电子书，请拖入 Books 目录，自定义字体放入 Fonts 目录。");

    draw_button(c, (pp_rect_t){ 60, (int16_t)(cy + 206), (int16_t)(c->width - 120), 76 },
                "安全弹出并重扫本地书库 (KEY2)", true);
}

static void render_view_lightbox(pp_canvas_t *c) {
    pp_canvas_clear(c);
    const int top_h = topbar_height(c->height);
    draw_topbar(c, "◀ 返回图文页", s_app.lightbox_zoom_2x ? "2x 放大" : "1x 全宽");

    uint16_t box_w = (uint16_t)(c->width - 32);
    uint16_t box_h = (uint16_t)(c->height - top_h - 68);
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
        int dst_y0 = top_h + 10 + (box_h - draw_h) / 2;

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
    } else {
        int fw = c->width - 96;
        int fh = 160;
        int fx = (c->width - fw) / 2;
        int fy = top_h + ((int)box_h - fh) / 2;
        pp_canvas_fill_rect(c, fx, fy, fw, fh, PP_GRAY_PAPER_TINT);
        pp_canvas_stroke_rect(c, fx, fy, fw, fh, 2, PP_GRAY_BLACK);
        const char *msg = "该插图格式暂不支持或超出内存预算";
        int mw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, msg);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                          fx + (fw - (mw < fw - 24 ? mw : fw - 24)) / 2,
                          fy + (fh - PP_UI_PX_BADGE) / 2, fw - 24, msg);
    }

    const char *cap = s_app.lightbox_caption[0] ? s_app.lightbox_caption : "轻触图片或按 KEY1 / KEY3 切换 1x / 2x 缩放";
    int cw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, cap);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      (c->width - (cw < c->width - 40 ? cw : c->width - 40)) / 2,
                      c->height - 44, c->width - 40, cap);
}

static void render_view_low_battery_cutoff(pp_canvas_t *c) {
    pp_canvas_clear(c);
    int bx = 36, bw = c->width - 72, bh = 380;
    int by = (c->height - bh) / 2;
    pp_canvas_fill_rect(c, bx, by, bw, bh, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, bx, by, bw, bh, 3, PP_GRAY_BLACK);

    // 矢量空电图标（无 Emoji 缺字风险） / Crisp vector empty-battery icon
    int ix = c->width / 2 - 42;
    int iy = by + 34;
    pp_canvas_stroke_rect(c, ix, iy, 76, 40, 3, PP_GRAY_BLACK);
    pp_canvas_fill_rect(c, ix + 76, iy + 11, 8, 18, PP_GRAY_BLACK);
    pp_canvas_fill_rect(c, ix + 8, iy + 8, 6, 24, PP_GRAY_BLACK);

    const char *t1 = "电量已耗尽 (<= 3% 保护)";
    int w1 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, t1);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 2, PP_GRAY_BLACK,
                      (c->width - (w1 < bw - 40 ? w1 : bw - 40)) / 2, by + 98, bw - 40, t1);

    int ny = draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_BLACK,
                                          bx + 32, by + 166, bw - 64, 96, 40,
                                          "当前阅读进度已双备份安全落盘至 TF 卡与机身 LittleFS。");
    (void)draw_wrapped_ui_paragraph_ex(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 2, PP_GRAY_DARK,
                                       bx + 32, ny + 14, bw - 64, 90, 40,
                                       "请连接 Type-C 数据线充电后按右侧电源键开机。");
}

static uint32_t lock_key_hash_bytes(uint32_t seed, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = seed ? seed : 2166136261U;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint32_t)p[i];
        h *= 16777619U;
    }
    return h;
}

static bool is_wallpaper_image_ext(const char *name) {
    if (!name) return false;
    const char *ext = strrchr(name, '.');
    if (!ext) return false;
    return strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0 ||
           strcasecmp(ext, ".png") == 0 || strcasecmp(ext, ".bmp") == 0;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcasecmp(sa, sb);
}

static void collect_wallpaper_dir(const char *dir_path, int depth,
                                  char **out_paths, int max_wp, int *io_count) {
    if (!dir_path || !out_paths || !io_count || *io_count >= max_wp) return;
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *io_count < max_wp) {
        if (ent->d_name[0] == '.') continue;
        char full[PP_MAX_PATH];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 1) {
                collect_wallpaper_dir(full, depth + 1, out_paths, max_wp, io_count);
            }
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size <= 16 || !is_wallpaper_image_ext(ent->d_name)) {
            continue;
        }
        size_t len = (size_t)n + 1U;
        char *copy = (char *)hal_psram_alloc(len);
        if (!copy) break;
        memcpy(copy, full, len);
        out_paths[(*io_count)++] = copy;
    }
    closedir(d);
}

static int collect_wallpaper_paths(char **out_paths, int max_wp) {
    if (!out_paths || max_wp <= 0 || !hal_storage_is_mounted()) return 0;

    // 兼容标准 /wallpapers、大小写/单复数变体、历史 /Lockscreen 与中文 /壁纸目录（支持 1 级子目录）。
    // Scan /wallpapers first, then common case/singular/legacy/Chinese folder aliases (including 1-level subfolders).
    const char *sub_candidates[] = {
        "wallpapers", "Wallpapers", "wallpaper", "Wallpaper", "Lockscreen", "壁纸"
    };
    char dir_path[PP_MAX_PATH] = { 0 };
    int count = 0;
    for (size_t s = 0; s < sizeof(sub_candidates) / sizeof(sub_candidates[0]); ++s) {
        snprintf(dir_path, sizeof(dir_path), "%s/%s", hal_sdcard_root(), sub_candidates[s]);
        collect_wallpaper_dir(dir_path, 0, out_paths, max_wp, &count);
        if (count > 0) break;
    }
    if (count > 1) qsort(out_paths, (size_t)count, sizeof(out_paths[0]), cmp_str_ptr);
    return count;
}

static void render_sleep_dark_vertical_bg(pp_canvas_t *c, const char *title,
                                          const char *badge, uint8_t pct) {
    // 黑底竖排大字函套锁屏：纯黑底色、极细双线白框、右起竖排大号书名与左下反白「墨简」印章。
    // Dark vertical slipcase lockscreen: pure black backdrop, double white hairline frame,
    // large right-to-left vertical title columns, and bottom-left inverted "墨简" seal.
    pp_canvas_fill_rect(c, 0, 0, c->width, c->height, PP_GRAY_BLACK);
    const int mx = (c->height < 800) ? 36 : 32;
    const int my = (c->height < 800) ? 28 : 36;
    pp_canvas_stroke_rect(c, mx, my, c->width - mx * 2, c->height - my * 2, 2, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, mx + 8, my + 8, c->width - (mx + 8) * 2, c->height - (my + 8) * 2, 1, PP_GRAY_MID);

    const char *src = (title && title[0]) ? title : "墨简静读";
    const uint8_t fsz = (c->height < 800) ? 52U : 64U;
    const int step_y  = (int)fsz + 12;
    const int col_gap = (int)fsz + 24;
    const int top_y   = my + ((c->height < 800) ? 56 : 112);
    const int bot_y   = c->height - my - ((c->height < 800) ? 110 : 168);
    int max_per_col   = (bot_y - top_y) / step_y;
    if (max_per_col < 4) max_per_col = 4;

    // 解析 UTF-8 码点以便逐字竖排 / Decode UTF-8 codepoints for vertical column layout
    char glyphs[36][8];
    int gcnt = 0;
    const char *p = src;
    while (*p && gcnt < 36) {
        const char *prev = p;
        uint32_t cp = pp_utf8_next(&p);
        if (!cp) break;
        if (cp == '\r' || cp == '\n') continue;
        size_t clen = (size_t)(p - prev);
        if (clen >= sizeof(glyphs[0])) clen = sizeof(glyphs[0]) - 1U;
        memcpy(glyphs[gcnt], prev, clen);
        glyphs[gcnt][clen] = '\0';
        gcnt++;
    }
    int cols = (gcnt + max_per_col - 1) / max_per_col;
    if (cols < 1) cols = 1;
    if (cols > 3) cols = 3;

    int total_w = cols * (int)fsz + (cols - 1) * 24;
    int right_col_x = (c->width + total_w) / 2 - (int)fsz;
    for (int i = 0; i < gcnt && i < cols * max_per_col; ++i) {
        int col = i / max_per_col;
        int row = i % max_per_col;
        int gx = right_col_x - col * col_gap;
        int gy = top_y + row * step_y;
        int gw = pp_font_measure_utf8(PP_FONT_ROLE_BODY, fsz, glyphs[i]);
        int cx = gx + ((int)fsz - gw) / 2;
        if (cx < mx + 16) cx = mx + 16;
        pp_font_draw_utf8(c, PP_FONT_ROLE_BODY, fsz, 1, 3, PP_GRAY_WHITE, cx, gy, (int)fsz + 12, glyphs[i]);
    }

    // 左下角反白方印「墨简」 / Bottom-left crisp white seal stamp
    int sx = mx + 36;
    int sy = c->height - my - 132;
    pp_canvas_fill_rect(c, sx, sy, 68, 68, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, sx + 4, sy + 4, 60, 60, 2, PP_GRAY_BLACK);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 1, 3, PP_GRAY_BLACK,
                      sx + 8, sy + 18, 56, "墨简");

    // 底栏副标：格式 · 已读进度 · 唤醒提示
    char foot[128];
    snprintf(foot, sizeof(foot), "%s · 已读 %u%% · 短按电源键唤醒",
             (badge && badge[0]) ? badge : "静读", (unsigned)pct);
    int fw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, foot);
    int max_fw = c->width - mx * 2 - 40;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_LIGHT,
                      (c->width - (fw < max_fw ? fw : max_fw)) / 2,
                      c->height - my - 46, max_fw, foot);
}

static bool render_sleep_wallpaper_bg(pp_canvas_t *c, const char *wp_path, uint32_t idx_1based, uint32_t total) {
    pp_decoded_image_t dec;
    bool ok = pp_image_decode_cover_file_4bpp(wp_path, c->width, c->height, false, &dec) &&
              dec.pixels_4bpp != NULL;
    if (!ok) return false;

    pp_canvas_fill_rect(c, 0, 0, c->width, c->height, PP_GRAY_WHITE);
    int dx = ((int)c->width - (int)dec.width) / 2;
    int dy = ((int)c->height - (int)dec.height) / 2;
    pp_canvas_blit_4bpp(c, dx, dy, dec.pixels_4bpp, dec.width, dec.height);

    char badge[64];
    snprintf(badge, sizeof(badge), "壁纸 %u/%u · 短按电源键唤醒", (unsigned)idx_1based, (unsigned)total);
    int bw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, badge) + 28;
    if (bw > c->width - 32) bw = c->width - 32;
    int bx = c->width - bw - 16;
    int by = c->height - 50;
    pp_canvas_fill_rect(c, bx, by, bw, 36, PP_GRAY_BLACK);
    pp_canvas_stroke_rect(c, bx, by, bw, 36, 1, PP_GRAY_WHITE);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                      bx + 14, by + 6, bw - 20, badge);
    return true;
}

static epd_refresh_mode_t render_view_sleep(pp_canvas_t *c) {
    uint8_t style = s_app.cfg.sleep_screen_style % PP_SLEEP_STYLE_COUNT;
    pp_reading_anchor_t fallback_anc;
    memset(&fallback_anc, 0, sizeof(fallback_anc));
    const pp_reading_anchor_t *anc_src = s_app.has_resume_card
        ? &s_app.resume_anchor
        : ((!s_app.doc && pp_store_load_last_session(&fallback_anc)) ? &fallback_anc : NULL);

    // 风格 4：26 周阅读热力图与打卡记录全屏锁屏
    if (style == PP_SLEEP_READING_HEATMAP) {
        refresh_pmu_snapshot();
        (void)pp_store_load_stats_overview(&s_app.pmu, &s_app.stats_ov);
        const char *active_t = s_app.doc ? pp_book_title(s_app.doc)
                                         : (anc_src ? anc_src->book_title : NULL);
        pp_store_draw_fullscreen_heatmap(c, &s_app.stats_ov, active_t);
        (void)draw_status_battery(c, c->width - 32, 12, PP_UI_PX_FOOTER);
        return EPD_REFRESH_FULL_GC16;
    }

    // 风格 0 / 3：定格当前页面（零闪烁仅刷右下角微型 [休眠] 徽标，可选叠加透明 PNG）
    if (style == PP_SLEEP_RETAIN_PAGE || style == PP_SLEEP_CUSTOM_PNG) {
        if (style == PP_SLEEP_CUSTOM_PNG && hal_storage_is_mounted()) {
            char png_p[PP_MAX_PATH];
            snprintf(png_p, sizeof(png_p), "%s/Lockscreen/overlay.png", hal_sdcard_root());
            (void)pp_image_overlay_png_file(c, png_p);
        }
        char badge[72];
        snprintf(badge, sizeof(badge), "已休眠 · 电量 %u%% · 短按电源键唤醒",
                 (unsigned)s_app.pmu.battery_percent);
        int bw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, badge) + 28;
        if (bw > c->width - 32) bw = c->width - 32;
        int bx = c->width - bw - 16;
        int by = c->height - 50;
        pp_canvas_fill_rect(c, bx, by, bw, 36, PP_GRAY_BLACK);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                          bx + 14, by + 6, bw - 20, badge);
        return (style == PP_SLEEP_CUSTOM_PNG) ? EPD_REFRESH_FULL_GC16 : EPD_REFRESH_FAST_DU;
    }

    // 风格 6：/sdcard/wallpapers/ 多图轮播锁屏（流式低内存解码 + 单图失败自动跳过 + 4bpp .raw 预渲染缓存）
    if (style == PP_SLEEP_WALLPAPER_CYCLE) {
        enum { MAX_WP = 64 };
        char *wp_paths[MAX_WP];
        int wp_total = collect_wallpaper_paths(wp_paths, MAX_WP);
        uint16_t cur_idx = s_app.cfg.wallpaper_index;
        bool rendered = false;
        if (wp_total > 0) {
            uint32_t wp_total_u = (uint32_t)wp_total;
            for (int attempt = 0; attempt < wp_total; ++attempt) {
                uint32_t try_idx = (uint32_t)((cur_idx + (uint32_t)attempt) % wp_total_u);
                const char *wp_path = wp_paths[try_idx];
                struct stat st;
                uint32_t fsz_u = 0, mtime_u = 0;
                if (stat(wp_path, &st) == 0) {
                    fsz_u   = (uint32_t)st.st_size;
                    mtime_u = (uint32_t)st.st_mtime;
                }
                uint32_t idx_1based = try_idx + 1U;
                uint32_t kh = lock_key_hash_bytes(0U, wp_path, strlen(wp_path));
                kh = lock_key_hash_bytes(kh, &fsz_u, sizeof(fsz_u));
                kh = lock_key_hash_bytes(kh, &mtime_u, sizeof(mtime_u));
                kh = lock_key_hash_bytes(kh, &idx_1based, sizeof(idx_1based));
                kh = lock_key_hash_bytes(kh, &wp_total_u, sizeof(wp_total_u));

                bool loaded = pp_store_lock_cache_load(c->fb, c->width, c->height, style, kh);
                if (loaded) {
                    hal_display_mark_dirty(0, 0, c->width, c->height);
                } else if (render_sleep_wallpaper_bg(c, wp_path, idx_1based, wp_total_u)) {
                    (void)pp_store_lock_cache_save(c->fb, c->width, c->height, style, kh);
                    loaded = true;
                }
                if (loaded) {
                    s_app.cfg.wallpaper_index = (uint16_t)((try_idx + 1U) % wp_total_u);
                    (void)pp_store_save_config(&s_app.cfg);
                    rendered = true;
                    break;
                }
            }
            for (int i = 0; i < wp_total; ++i) hal_psram_free(wp_paths[i]);
        }
        if (rendered) {
            draw_status_battery_pill(c, c->width - 24, 16, PP_UI_PX_FOOTER);
            return EPD_REFRESH_FULL_GC16;
        }
        // 目录为空与全部解码失败区分提示，避免目录内已有图片却误报为空目录。
        // Distinguish empty folder from all-decode-failed so existing wallpapers never falsely report empty.
        pp_canvas_clear(c);
        (void)draw_status_battery(c, c->width - 28, 24, PP_UI_PX_FOOTER);
        char m1_buf[72];
        const char *m1 = "wallpapers/ 目录暂无壁纸图片";
        const char *m2 = "请通过无线传书「壁纸」或放入 TF 卡 /wallpapers/ 目录";
        if (wp_total > 0) {
            snprintf(m1_buf, sizeof(m1_buf), "壁纸图片解码失败（检测到 %d 张）", wp_total);
            m1 = m1_buf;
            m2 = "请确认图片为标准 JPG / PNG / BMP 且未损坏";
        }
        int w1 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, m1);
        int w2 = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, m2);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 2, PP_GRAY_BLACK,
                          (c->width - (w1 < c->width - 48 ? w1 : c->width - 48)) / 2,
                          c->height / 2 - 44, c->width - 48, m1);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                          (c->width - (w2 < c->width - 48 ? w2 : c->width - 48)) / 2,
                          c->height / 2 + 24, c->width - 48, m2);
        return EPD_REFRESH_FULL_GC16;
    }

    // 提取当前/最近在读书籍元信息供风格 1（书封）与风格 5（黑底竖排大字）复用
    char clean_t[PP_MAX_NAME] = { 0 };
    const char *t = "墨简静读";
    const char *b = "PicoPure";
    uint8_t pct   = 0;
    uint32_t crc  = 1U;
    if (s_app.doc) {
        t   = pp_book_title(s_app.doc);
        b   = pp_book_badge(s_app.doc);
        pct = pp_book_progress_pct(s_app.doc);
        pp_reading_anchor_t cur_anc;
        pp_book_fill_anchor(s_app.doc, &cur_anc);
        crc = cur_anc.book_crc32 ? cur_anc.book_crc32 : 1U;
    } else if (anc_src) {
        if (anc_src->book_path[0]) {
            pp_book_clean_filename_title(anc_src->book_path, clean_t, sizeof(clean_t));
        }
        t   = clean_t[0] ? clean_t : anc_src->book_title;
        b   = anc_src->format[0] ? anc_src->format : "藏书";
        pct = anc_src->progress_pct;
        crc = anc_src->book_crc32 ? anc_src->book_crc32 : 1U;
    }

    uint32_t font_kh = lock_key_hash_bytes(0U, s_app.cfg.style.font_file, strlen(s_app.cfg.style.font_file));
    font_kh = lock_key_hash_bytes(font_kh, &s_app.cfg.style.face_index, sizeof(s_app.cfg.style.face_index));
    font_kh = lock_key_hash_bytes(font_kh, &s_app.cfg.ui_follow_reader_font, sizeof(s_app.cfg.ui_follow_reader_font));

    // 风格 5：黑底竖排大字函套锁屏（带 4bpp .raw 预渲染缓存）
    if (style == PP_SLEEP_DARK_VERTICAL) {
        uint32_t kh = lock_key_hash_bytes(crc ^ font_kh, t ? t : "", t ? strlen(t) : 0U);
        kh = lock_key_hash_bytes(kh, &pct, sizeof(pct));
        if (pp_store_lock_cache_load(c->fb, c->width, c->height, style, kh)) {
            hal_display_mark_dirty(0, 0, c->width, c->height);
        } else {
            render_sleep_dark_vertical_bg(c, t, b, pct);
            (void)pp_store_lock_cache_save(c->fb, c->width, c->height, style, kh);
        }
        // 右上角反白电量徽标 / Top-right crisp white battery badge on dark backdrop
        char bat[32];
        snprintf(bat, sizeof(bat), "电量 %u%%", (unsigned)s_app.pmu.battery_percent);
        int bw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, bat);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                          c->width - 54 - bw, 50, bw + 8, bat);
        return EPD_REFRESH_FULL_GC16;
    }

    if (style == PP_SLEEP_BOOK_COVER) {
        uint32_t kh = lock_key_hash_bytes(crc ^ font_kh, t ? t : "", t ? strlen(t) : 0U);
        kh = lock_key_hash_bytes(kh, &pct, sizeof(pct));
        if (pp_store_lock_cache_load(c->fb, c->width, c->height, style, kh)) {
            hal_display_mark_dirty(0, 0, c->width, c->height);
            draw_status_battery_pill(c, c->width - 24, 18, PP_UI_PX_FOOTER);
            return EPD_REFRESH_FULL_GC16;
        }

        // 优先展示 EPUB/CBZ/FB2 内嵌真实封面图（Aspect-Fill 居中裁切满屏铺满无白边）；无封面回退线装书封。
        // Prefer full-bleed aspect-fill embedded cover art (EPUB/CBZ/FB2); fall back to thread-bound cover.
        pp_decoded_image_t cov_img;
        bool has_real_cov = false;
        if (s_app.doc && pp_book_has_cover(s_app.doc)) {
            has_real_cov = pp_book_fetch_cover(s_app.doc, c->width, c->height, &cov_img) &&
                           cov_img.pixels_4bpp != NULL;
        } else if (!s_app.doc && anc_src && anc_src->book_path[0]) {
            has_real_cov = pp_book_fetch_cover_from_path(anc_src->book_path,
                                                         c->width, c->height, &cov_img) &&
                           cov_img.pixels_4bpp != NULL;
        }

        if (has_real_cov) {
            pp_canvas_fill_rect(c, 0, 0, c->width, c->height, PP_GRAY_WHITE);
            int cov_x = ((int)c->width - (int)cov_img.width) / 2;
            int cov_y = ((int)c->height - (int)cov_img.height) / 2;
            pp_canvas_blit_4bpp(c, cov_x, cov_y, cov_img.pixels_4bpp, cov_img.width, cov_img.height);

            char foot[160];
            snprintf(foot, sizeof(foot), "%s · 已读 %u%% · 短按电源键唤醒",
                     t && t[0] ? t : "墨简静读", (unsigned)pct);
            int fw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, foot);
            int bw = fw + 28;
            if (bw > c->width - 32) bw = c->width - 32;
            int bx = (c->width - bw) / 2;
            int by = c->height - 50;
            pp_canvas_fill_rect(c, bx, by, bw, 36, PP_GRAY_BLACK);
            pp_canvas_stroke_rect(c, bx, by, bw, 36, 1, PP_GRAY_WHITE);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 3, PP_GRAY_WHITE,
                              bx + 14, by + 6, bw - 20, foot);
        } else {
            pp_store_draw_fullscreen_cover(c, crc, t, b, pct);
        }
        (void)pp_store_lock_cache_save(c->fb, c->width, c->height, style, kh);
        draw_status_battery_pill(c, c->width - 24, 18, PP_UI_PX_FOOTER);
        return EPD_REFRESH_FULL_GC16;
    }

    // 风格 2：诗词节气静读页
    pp_canvas_clear(c);
    (void)draw_status_battery(c, c->width - 28, 24, PP_UI_PX_FOOTER);
    const char *poem = "空山不见人，但闻人语响。";
    const char *sub  = "— 王维《鹿柴》 · 墨简静读 —";
    int pw = pp_font_measure_utf8(PP_FONT_ROLE_BODY, 44, poem);
    pp_font_draw_utf8(c, PP_FONT_ROLE_BODY, 44, 1, 2, PP_GRAY_BLACK,
                      (c->width - (pw < c->width - 48 ? pw : c->width - 48)) / 2,
                      c->height / 2 - 52, c->width - 48, poem);
    int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, sub);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                      (c->width - sw) / 2, c->height / 2 + 28, c->width - 48, sub);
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
        case PP_VIEW_BOOK_FINISHED_POPOVER:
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
        case PP_VIEW_CHAPTER_SEARCH:
            render_view_chapter_search(&c);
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

    // 导览蒙版可叠加于首启阅读页或设置页「重看导览」，关闭后原路返回当前视图。
    // Onboarding overlay renders atop Reader (first boot) or Settings (replay), dismissing cleanly in place.
    if (s_app.show_onboarding && s_app.view != PP_VIEW_SLEEP && s_app.view != PP_VIEW_LOW_BATTERY_CUTOFF) {
        render_onboarding_overlay(&c);
    } else if (s_app.show_credits && s_app.view == PP_VIEW_SETTINGS) {
        render_credits_overlay(&c);
    }

    if (mode == EPD_REFRESH_FULL_GC16) {
        s_app.flips_since_gc16 = 0;
    }
    pp_canvas_commit(mode);
}

static epd_refresh_mode_t decide_reader_flip_mode(void) {
    // 翻入含灰阶插图页时自动升级为 MODE_GC16 细腻刷新。
    // Automatically promote to full GC16 when flipping onto a grayscale figure page.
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

// 唤醒加载期单步轻量局部提示：在右下角以白底黑框黑字刷出“正在唤醒 · 加载中…”，
// 与黑底白字休眠徽标形成清晰反差，既即时反馈电源键已响应，又不消耗冷启完整清屏基准。
// Fast partial wake badge (black text on white box with black border) in the bottom-right corner
// so it contrasts sharply against the white-on-black sleep badge without consuming cold clear.
static void paint_wake_hint_badge(void) {
    pp_canvas_t c;
    if (!pp_canvas_begin(&c)) return;
    const char *msg = "正在唤醒 · 加载中…";
    int bw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, msg) + 32;
    if (bw > c.width - 32) bw = c.width - 32;
    int bx = c.width - bw - 16;
    int by = c.height - 50;
    pp_canvas_fill_rect(&c, bx, by, bw, 36, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(&c, bx, by, bw, 36, 2, PP_GRAY_BLACK);
    pp_font_draw_utf8(&c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 1, 3, PP_GRAY_BLACK,
                      bx + 16, by + 6, bw - 24, msg);
    hal_display_commit_wake_hint();
}

// 开屏三步极简水墨过渡（利用 8 帧短跟随 DU，合并为单次上电/单次下电，扫描总耗时约 170ms）。
// Three-step minimal ink boot transition using 8-frame follow DU in a single HV power cycle (~170ms scan).
static void play_boot_ink_transition(void) {
    if (!s_app.cfg.boot_anim_enabled || s_app.safe_mode_active) return;

    const int cw = (int)hal_display_width();
    const int ch = (int)hal_display_height();
    const int cx = cw / 2;
    const int cy = ch / 2;

    // 帧 1：居中反黑方印「墨简」初显（保持高压轨，免 500ms 帧间下电阻塞）
    {
        pp_canvas_t c;
        if (!pp_canvas_begin(&c)) return;
        // 先洗白完整动画卡片，给后续副标与收束外框保留至少 16px 白边。
        // Wash the full animation card first, leaving at least 16px of white margin around later frames.
        const int wash_w = 392, wash_h = 252;
        pp_canvas_fill_rect(&c, cx - wash_w / 2, cy - 102, wash_w, wash_h, PP_GRAY_WHITE);
        int bw = 112, bh = 112;
        pp_canvas_fill_rect(&c, cx - bw / 2, cy - bh / 2, bw, bh, PP_GRAY_BLACK);
        pp_canvas_stroke_rect(&c, cx - bw / 2 + 6, cy - bh / 2 + 6, bw - 12, bh - 12, 2, PP_GRAY_WHITE);
        const char *seal = "墨简";
        int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, seal);
        pp_font_draw_utf8(&c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 3, PP_GRAY_WHITE,
                          cx - sw / 2, cy - PP_UI_PX_LG / 2, bw - 12, seal);
        hal_display_commit_boot_anim_frame(false);
    }

    // 帧 2：墨线向两侧舒展 + 英文副标（保持高压轨）
    {
        pp_canvas_t c;
        if (!pp_canvas_begin(&c)) {
            hal_display_commit_boot_anim_frame(true);
            return;
        }
        int rw = 260;
        pp_canvas_fill_rect(&c, cx - rw / 2, cy + 72, rw, 3, PP_GRAY_BLACK);
        const char *sub = "PicoPure · 静读";
        int tw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, sub);
        pp_canvas_fill_rect(&c, cx - tw / 2 - 16, cy + 88, tw + 32, 38, PP_GRAY_WHITE);
        pp_font_draw_utf8(&c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_BLACK,
                          cx - tw / 2, cy + 92, tw + 8, sub);
        hal_display_commit_boot_anim_frame(false);
    }

    // 帧 3：细线外框收束定格，末帧结束立即关断 SY7636A 高压轨
    {
        pp_canvas_t c;
        if (!pp_canvas_begin(&c)) {
            hal_display_commit_boot_anim_frame(true);
            return;
        }
        int fw = 360, fh = 220;
        pp_canvas_stroke_rect(&c, cx - fw / 2, cy - 86, fw, fh, 2, PP_GRAY_BLACK);
        hal_display_commit_boot_anim_frame(true);
    }
}

static void return_to_library_clean(void) {
    close_active_book_clean();
    scan_library_dir();
    s_app.view = PP_VIEW_LIBRARY;
    s_app.lib_key2_guard_until_ms = hal_uptime_ms() + 350ULL;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void show_book_finished_popover(void) {
    pause_reader_view_timing();
    save_active_book_progress();
    s_app.view = PP_VIEW_BOOK_FINISHED_POPOVER;
    paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
}

// 统一阅读页翻页热路径：先刷屏再后置防抖落盘 + 刷后预排下一页并预热字形，压低按键到出字延迟！
// Unified reader page-turn hot path: commit frame first, debounce persistence, then prefetch next page!
static void perform_reader_page_turn(int dir) {
    const uint16_t cw = hal_display_width();
    const uint16_t ch = hal_display_height();
    bool moved = (dir > 0)
        ? pp_book_next_page(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page)
        : pp_book_prev_page(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page);
    if (moved) {
        track_reading_activity_delta(1);
        sync_page_excerpt_underlines();
        paint_current_view(decide_reader_flip_mode(), false);

        s_app.progress_dirty          = true;
        s_app.progress_dirty_since_ms = hal_uptime_ms();
        s_app.progress_dirty_flips++;
        s_app.prefetch_pending        = true;

        // 连续翻满 5 页时在刷屏完成后顺手落盘，既防丢进度又将闪存写次数与翻页阻塞降为 1/5。
        // Flush after every 5 turns post-paint (or after 3s idle) to slash flash wear & turn latency.
        if (s_app.progress_dirty_flips >= 5U) {
            save_active_book_progress();
        }
        // 利用当前页刚刷完的阅读阅读间隙预排下一页并预热字形（仅 ~10-20ms，用户完全无感知）。
        // Prefetch next page & warm glyphs right after frame commit while user starts reading.
        if (s_app.view == PP_VIEW_READER && !s_app.show_onboarding) {
            (void)pp_book_prefetch_next(s_app.doc, cw, ch, &s_app.cfg);
            s_app.prefetch_pending = false;
        }
    } else if (dir > 0) {
        show_book_finished_popover();
    }
}

static void sync_selected_font_idx(void) {
    s_app.selected_font_idx = 0;
    if (!s_app.cfg.style.font_file[0]) return;
    int cnt = pp_font_count();
    for (int i = 0; i < cnt; ++i) {
        const pp_font_entry_t *fe = pp_font_get_entry(i);
        if (strcmp(fe->file_name, s_app.cfg.style.font_file) == 0 &&
            fe->face_index == s_app.cfg.style.face_index) {
            s_app.selected_font_idx = i;
            return;
        }
    }
    // 已选外置字体被删改后回退至内置字体，防止 selected_font_idx 越界或静默误改字体。
    // Reset to builtin font if the configured external font was removed to avoid stale index drift.
    s_app.cfg.style.font_file[0] = '\0';
    s_app.cfg.style.face_index   = 0;
}

static void ensure_fonts_scanned(void) {
    if (s_app.fonts_scanned || s_app.safe_mode_active || !hal_storage_is_mounted()) return;
    char fonts_dir[PP_MAX_PATH];
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
    pp_font_scan_directory(fonts_dir);
    sync_selected_font_idx();
    s_app.fonts_scanned = true;
}

static void reload_external_fonts_and_dicts(void) {
    pp_font_set_external_io_locked(false);
    s_app.fonts_scanned = false;
    if (s_app.safe_mode_active || !hal_storage_is_mounted()) {
        pp_font_reset_to_builtin();
        pp_dict_reload_external(NULL);
        return;
    }
    char fonts_dir[PP_MAX_PATH], dicts_dir[PP_MAX_PATH];
    snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
    snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts", hal_sdcard_root());
    pp_font_scan_directory(fonts_dir);
    sync_selected_font_idx();
    s_app.fonts_scanned = true;
    if (!pp_font_select_body(fonts_dir, s_app.cfg.style.font_file, s_app.cfg.style.face_index)) {
        s_app.cfg.style.font_file[0] = '\0';
        s_app.cfg.style.face_index   = 0;
        pp_font_reset_to_builtin();
    }
    pp_dict_reload_external(dicts_dir);
}

static void apply_font_panel_changes(void);

// 统一电源状态切换前收尾：停 Wi-Fi/USB MSC、提交未保存字号配置、落盘进度与配置、清开机守卫。
// Shared teardown before sleep/cutoff/power-off: stop active transfers, flush font/book/config, clear boot guard.
static void prepare_for_power_transition(bool repaint_library) {
    s_app.reset_prefs_armed = false;
    if (s_app.view == PP_VIEW_FONT_SETTINGS) {
        apply_font_panel_changes();
    }
    save_active_book_progress();
    pause_reader_view_timing();
    // 安全模式或外置字体尚处于安全模式抑制期时跳过写回 config.json，避免把临时清空的 font_file 永久覆盖到 SD 卡配置中。
    // Skip persisting config.json while Safe Mode (or its temporary font suppression) is active so SD font_file is preserved.
    if (!s_app.safe_mode_active && !s_app.safe_mode_font_suppressed) {
        (void)pp_store_save_config(&s_app.cfg);
    }

    if (s_app.opening_guard_active) {
        hal_boot_set_opening_flag(false);
        s_app.opening_guard_active = false;
    }

    if (s_app.view == PP_VIEW_WIFI_TRANSFER) {
        hal_wifi_portal_stop();
        reload_external_fonts_and_dicts();
        scan_library_dir();
        s_app.view = PP_VIEW_LIBRARY;
        if (repaint_library) {
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
        }
    } else if (s_app.view == PP_VIEW_USB_MSC) {
        hal_usb_msc_stop();
        reload_external_fonts_and_dicts();
        scan_library_dir();
        s_app.view = PP_VIEW_LIBRARY;
        if (repaint_library) {
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
        }
    }
}

static bool active_book_lost_after_wake(void) {
    if (!s_app.doc) return false;
    pp_reading_anchor_t cur_anc;
    pp_book_fill_anchor(s_app.doc, &cur_anc);
    const char *sd_root = hal_sdcard_root();
    bool is_sd_book = (sd_root && sd_root[0] &&
                       strncmp(cur_anc.book_path, sd_root, strlen(sd_root)) == 0);
    if (is_sd_book && !hal_storage_is_mounted()) return true;
    return !pp_book_resume_file(s_app.doc);
}

static void enter_sleep_flow(void) {
    uint8_t sstyle = s_app.cfg.sleep_screen_style % PP_SLEEP_STYLE_COUNT;
    bool retains_page = (sstyle == PP_SLEEP_RETAIN_PAGE || sstyle == PP_SLEEP_CUSTOM_PNG);
    prepare_for_power_transition(retains_page);

    bool had_overlay = (s_app.toast_msg[0] != '\0' || s_app.show_credits);
    s_app.toast_msg[0] = '\0';
    s_app.show_credits = false;

    if (s_app.view == PP_VIEW_READER_MENU ||
        s_app.view == PP_VIEW_FOOTNOTE_POPOVER ||
        s_app.view == PP_VIEW_DICT_POPOVER ||
        s_app.view == PP_VIEW_EXCERPT_POPOVER ||
        s_app.view == PP_VIEW_BOOK_FINISHED_POPOVER) {
        s_app.view = PP_VIEW_READER;
        had_overlay = true;
    }
    if (retains_page && had_overlay) {
        paint_current_view((s_app.view == PP_VIEW_READER) ? reader_restore_refresh_mode()
                                                          : EPD_REFRESH_PARTIAL_GC16, false);
    }

    s_app.prev_view_before_sleep = s_app.view;
    s_app.view = PP_VIEW_SLEEP;

    // 摄影壁纸、真实封面与自带纯黑底的「黑底竖排大字」锁屏不叠加深色反相，避免照片反色成负片。
    // Do not double-invert photo wallpapers, book covers, or the native dark-vertical slipcase screen.
    bool suspend_invert = s_app.cfg.dark_mode &&
                          (sstyle == PP_SLEEP_DARK_VERTICAL ||
                           sstyle == PP_SLEEP_WALLPAPER_CYCLE ||
                           sstyle == PP_SLEEP_BOOK_COVER);
    if (suspend_invert) {
        hal_display_set_dark_mode(false);
    }
    paint_current_view(EPD_REFRESH_FAST_DU, false);

    // 按设置的锁屏休眠策略进入两级阶梯（30 分钟内秒醒，超时转 CW32 断电）、快速浅睡或深度关机。
    // Enter pocket-safe Hybrid (30-min fast-wake -> CW32 zero-power), Light, or Deep sleep.
    hal_sleep_mode_t smode = HAL_SLEEP_MODE_HYBRID;
    uint32_t hybrid_sec = 1800U;
    if (s_app.cfg.sleep_power_mode == PP_SLEEP_POWER_LIGHT) {
        smode = HAL_SLEEP_MODE_LIGHT;
        hybrid_sec = 0U;
    } else if (s_app.cfg.sleep_power_mode == PP_SLEEP_POWER_DEEP) {
        smode = HAL_SLEEP_MODE_DEEP;
        hybrid_sec = 0U;
    }
    // 休眠卸载 SD 卡前先关闭外置流式字体与书籍 FILE 句柄，杜绝浅睡唤醒重挂载后旧句柄永久失效导致正文大面积缺字！
    // Suspend open SD FILE handles before hal_storage_unmount() so post-sleep remount never leaves dead handles.
    pp_book_suspend_file(s_app.doc);
    pp_font_suspend_files();
    hal_pmu_enter_sleep_ex(smode, hybrid_sec);
    // 浅睡/两级阶梯休眠返回时 SD 卡已重挂载，立即无损恢复字体与书籍文件流；若卡被拔出则安全退回书架。
    // Restore streamed font & book FILE handles on light/hybrid sleep return; fall back to Library if book vanished.
    if (hal_storage_is_mounted()) {
        pp_font_resume_files();
    }
    if (active_book_lost_after_wake()) {
        close_active_book_clean();
        scan_library_dir();
        s_app.prev_view_before_sleep = PP_VIEW_LIBRARY;
        show_toast("存储已移除，已返回书架", 2200ULL);
    }
}

static void trigger_critical_low_battery_cutoff(void) {
    prepare_for_power_transition(false);
    s_app.view = PP_VIEW_LOW_BATTERY_CUTOFF;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
    pp_book_suspend_file(s_app.doc);
    pp_font_suspend_files();
    hal_pmu_power_off();
}

static void start_wifi_transfer_view(void) {
    // 先关闭在读书籍并刷出提示（趁外置字体仍在线避免 UI 缺字），再暂停流式字体句柄启动无线传书。
    // Close active book and paint the status toast while external fonts are still live, then suspend font files.
    close_active_book_clean();

    show_toast("正在启动无线传书并搜索 Wi-Fi...", 1800ULL);
    paint_current_view(EPD_REFRESH_FAST_DU, false);
    // 无线传书期间彻底卸载并锁定外置字体与词典 SD 句柄，杜绝网页上传/覆盖/删除同名字库或词典时冲突！
    // Unload and lock external font & dictionary SD handles during Wi-Fi transfer so web uploads/deletes never race!
    pp_font_reset_to_builtin();
    pp_font_set_external_io_locked(true);
    pp_dict_reload_external(NULL);

    hal_wifi_portal_set_pin_required(s_app.cfg.wifi_pin_required);
    if (hal_wifi_portal_start(s_app.wifi_ssid, sizeof(s_app.wifi_ssid),
                              s_app.wifi_pwd, sizeof(s_app.wifi_pwd),
                              s_app.wifi_url, sizeof(s_app.wifi_url),
                              &s_app.wifi_is_sta)) {
        s_app.toast_msg[0]    = '\0';
        s_app.wifi_pin[0]     = '\0';
        (void)hal_wifi_portal_get_pin(s_app.wifi_pin, sizeof(s_app.wifi_pin));
        s_app.wifi_remain_sec = 300;
        snprintf(s_app.wifi_status_line, sizeof(s_app.wifi_status_line),
                 "等待手机扫码连接...（5 分钟无传输自动关闭射频）");
        uint32_t init_rem = 300;
        char init_status[128] = { 0 };
        if (hal_wifi_portal_poll(&init_rem, init_status, sizeof(init_status)) && init_status[0]) {
            s_app.wifi_remain_sec = init_rem;
            snprintf(s_app.wifi_status_line, sizeof(s_app.wifi_status_line), "%s", init_status);
        }
        s_app.view = PP_VIEW_WIFI_TRANSFER;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    } else {
        reload_external_fonts_and_dicts();
        show_toast("无线传书启动失败，请重试", 2200ULL);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
    }
}

static void stop_wifi_transfer_view(void) {
    hal_wifi_portal_stop();
    int16_t browser_tz = hal_pmu_get_timezone();
    if (browser_tz != s_app.cfg.tz_offset_min) {
        s_app.cfg.tz_offset_min = browser_tz;
        (void)pp_store_save_config(&s_app.cfg);
    }
    reload_external_fonts_and_dicts();
    scan_library_dir();
    s_app.view = PP_VIEW_LIBRARY;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void start_usb_msc_view(void) {
    if (!hal_storage_is_mounted()) {
        show_toast("未检测到 TF 卡，请插卡后再试", 2200ULL);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }
    close_active_book_clean();
    pp_font_reset_to_builtin();
    pp_dict_reload_external(NULL);
    if (hal_usb_msc_start()) {
        s_app.view = PP_VIEW_USB_MSC;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    } else {
        // 启动失败后恢复外置字体与词典，确保用户回到设置/书架仍可正常阅读。
        // Restore external fonts & dicts if MSC failed to start so local reading stays intact.
        reload_external_fonts_and_dicts();
        show_toast("USB U 盘启动失败，请检查数据线", 2200ULL);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
    }
}

static void stop_usb_msc_view(void) {
    hal_usb_msc_stop();
    reload_external_fonts_and_dicts();
    scan_library_dir();
    s_app.view = PP_VIEW_LIBRARY;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

/* ---- 字体面板与设置项交互动作逻辑 / Font Panel & Settings Mutators ---- */

static void apply_font_panel_changes(void) {
    s_app.cfg.style = s_app.pending_style;
    s_app.safe_mode_font_suppressed = false;
    const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
    strncpy(s_app.cfg.style.font_file, fe->file_name, sizeof(s_app.cfg.style.font_file) - 1);
    s_app.cfg.style.face_index = fe->face_index;

    if (hal_storage_is_mounted()) {
        char fonts_dir[PP_MAX_PATH];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        if (!pp_font_select_body(fonts_dir, s_app.cfg.style.font_file, s_app.cfg.style.face_index)) {
            s_app.cfg.style.font_file[0] = '\0';
            s_app.cfg.style.face_index   = 0;
            s_app.selected_font_idx      = 0;
            pp_font_reset_to_builtin();
            show_toast("该字体暂不支持或超出内存，已回退内置字体", 2400ULL);
        }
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
}

static void apply_font_panel_and_return(void) {
    apply_font_panel_changes();
    s_app.read_tick_ms = hal_uptime_ms();
    s_app.view = PP_VIEW_READER;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void cycle_font_panel_row(int row, int old_focus) {
    if (row == 5) {
        apply_font_panel_and_return();
        return;
    }
    const bool had_active_preset = (s_app.cfg.active_preset >= 0);
    s_app.cfg.active_preset = -1;
    bool need_full_repaint = false;
    if (s_app.font_panel_tab == 0) {
        if (row == 0) {
            s_app.selected_font_idx = (s_app.selected_font_idx + 1) % pp_font_count();
            const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
            strncpy(s_app.pending_style.font_file, fe->file_name, sizeof(s_app.pending_style.font_file) - 1);
            s_app.pending_style.font_file[sizeof(s_app.pending_style.font_file) - 1] = '\0';
            s_app.pending_style.face_index = fe->face_index;
            char fonts_dir[PP_MAX_PATH] = { 0 };
            if (hal_storage_is_mounted()) snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
            if (!pp_font_select_body(fonts_dir, fe->file_name, fe->face_index)) {
                s_app.pending_style.font_file[0] = '\0';
                s_app.pending_style.face_index   = 0;
                s_app.selected_font_idx          = 0;
                pp_font_reset_to_builtin();
                show_toast("该字体暂不支持或超出内存，已回退内置字体", 2400ULL);
                need_full_repaint = true;
            } else if (s_app.cfg.ui_follow_reader_font) {
                need_full_repaint = true;
            }
        } else if (row == 1) {
            // 字形缓存键已含 weight_level，无需清空缓存即可瞬时对比 4 档字重。
            // Glyph cache key includes weight_level; keep cache warm for instant weight comparisons.
            s_app.pending_style.weight_level = (uint8_t)((s_app.pending_style.weight_level + 1U) & 3U);
        } else if (row == 2) {
            s_app.pending_style.contrast_mode = (uint8_t)((s_app.pending_style.contrast_mode + 1U) & 3U);
        } else if (row == 3) {
            s_app.cfg.ui_follow_reader_font = !s_app.cfg.ui_follow_reader_font;
            pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);
            need_full_repaint = true;
        } else if (row == 4) {
            s_app.cfg.epub_image_mode = (uint8_t)((s_app.cfg.epub_image_mode + 1U) % 3U);
        }
    } else {
        if (row == 0) {
            uint8_t sz = (uint8_t)(s_app.pending_style.font_size_px + 4U);
            if (sz > PP_BODY_FONT_MAX_PX) sz = PP_BODY_FONT_MIN_PX;
            s_app.pending_style.font_size_px = sz;
        } else if (row == 1) {
            static const int8_t ls_vals[] = { -1, 0, 1, 2, 4 };
            int idx = 0;
            for (int i = 0; i < 5; ++i) if (ls_vals[i] == s_app.pending_style.letter_spacing_px) idx = (i + 1) % 5;
            s_app.pending_style.letter_spacing_px = ls_vals[idx];
        } else if (row == 2) {
            static const uint16_t lh_vals[] = { 145, 165, 180, 195, 210 };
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
                // 横屏 4 态循环：双栏+底栏显 -> 单栏+底栏显 -> 双栏+底栏隐 -> 单栏+底栏隐。
                // Cycle 4 landscape combinations of 2-column spread and reader footer visibility.
                if (s_app.cfg.landscape_two_column) {
                    s_app.cfg.landscape_two_column = false;
                } else {
                    s_app.cfg.landscape_two_column  = true;
                    s_app.pending_style.show_footer = !s_app.pending_style.show_footer;
                }
            } else {
                static const uint8_t mh_vals[] = { 24, 36, 48, 64 };
                int idx = 0;
                for (int i = 0; i < 4; ++i) {
                    if (mh_vals[i] == s_app.pending_style.margin_h_px) idx = i + 1;
                }
                if (idx >= 4) {
                    s_app.pending_style.margin_h_px = mh_vals[0];
                    s_app.pending_style.show_footer = !s_app.pending_style.show_footer;
                } else {
                    s_app.pending_style.margin_h_px = mh_vals[idx];
                }
            }
        }
    }
    if (need_full_repaint) {
        paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
    } else {
        paint_font_panel_partial(true, had_active_preset, row, old_focus);
    }
}

static void apply_preset_slot(int pidx) {
    if (pidx < 0 || pidx >= PP_PRESET_COUNT) return;
    ensure_fonts_scanned();
    const pp_style_preset_t *p = &s_app.cfg.presets[pidx];
    s_app.cfg.active_preset               = (int8_t)pidx;
    s_app.pending_style.font_size_px      = p->font_size_px;
    s_app.pending_style.weight_level      = p->weight_level;
    s_app.pending_style.contrast_mode     = p->contrast_mode;
    s_app.pending_style.letter_spacing_px = p->letter_spacing_px;
    s_app.pending_style.line_height_x100  = p->line_height_x100;
    s_app.pending_style.para_spacing_x100 = p->para_spacing_x100;
    s_app.pending_style.margin_h_px       = p->margin_h_px;
    strncpy(s_app.pending_style.font_file, p->font_file, sizeof(s_app.pending_style.font_file) - 1);
    s_app.pending_style.font_file[sizeof(s_app.pending_style.font_file) - 1] = '\0';
    s_app.pending_style.face_index        = p->face_index;

    s_app.selected_font_idx = 0;
    if (p->font_file[0]) {
        int cnt = pp_font_count();
        for (int i = 0; i < cnt; ++i) {
            const pp_font_entry_t *fe = pp_font_get_entry(i);
            if (strcmp(fe->file_name, p->font_file) == 0 && fe->face_index == p->face_index) {
                s_app.selected_font_idx = i;
                break;
            }
        }
    }
    const pp_font_entry_t *sel_fe = pp_font_get_entry(s_app.selected_font_idx);
    if (s_app.selected_font_idx > 0 && hal_storage_is_mounted()) {
        char fonts_dir[PP_MAX_PATH];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        if (!pp_font_select_body(fonts_dir, sel_fe->file_name, sel_fe->face_index)) {
            s_app.pending_style.font_file[0] = '\0';
            s_app.pending_style.face_index   = 0;
            s_app.selected_font_idx          = 0;
            pp_font_reset_to_builtin();
            show_toast("预设字体加载失败，已回退内置字体", 2400ULL);
        }
    } else {
        s_app.pending_style.font_file[0] = '\0';
        s_app.pending_style.face_index   = 0;
        pp_font_reset_to_builtin();
    }
    pp_font_clear_glyph_cache();
    paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
}

static void save_current_to_preset_slot(int pidx) {
    if (pidx < 0 || pidx >= PP_PRESET_COUNT) return;
    pp_style_preset_t *p = &s_app.cfg.presets[pidx];
    const pp_font_entry_t *fe = pp_font_get_entry(s_app.selected_font_idx);
    p->font_size_px      = s_app.pending_style.font_size_px;
    p->weight_level      = s_app.pending_style.weight_level;
    p->contrast_mode     = s_app.pending_style.contrast_mode;
    p->letter_spacing_px = s_app.pending_style.letter_spacing_px;
    p->line_height_x100  = s_app.pending_style.line_height_x100;
    p->para_spacing_x100 = s_app.pending_style.para_spacing_x100;
    p->margin_h_px       = s_app.pending_style.margin_h_px;
    strncpy(p->font_file, fe->file_name, sizeof(p->font_file) - 1);
    p->font_file[sizeof(p->font_file) - 1] = '\0';
    p->face_index        = fe->face_index;

    s_app.cfg.active_preset = (int8_t)pidx;
    (void)pp_store_save_config(&s_app.cfg);

    char msg[64];
    snprintf(msg, sizeof(msg), "✓ 已存入预设 %d（含字体与间距）", pidx + 1);
    show_toast(msg, 1800ULL);
    paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
}

static void trigger_local_ota_from_settings(void) {
    // 本地 OTA <30% 低电安全拦截（充电中放行，含 0% 电量），防止刷写闪存中途掉电损坏分区。
    // Block local OTA below 30% battery (including 0%) when unplugged to prevent mid-flash brownouts.
    refresh_pmu_snapshot();
    if (s_app.pmu_valid && !s_app.pmu.is_charging && s_app.pmu.battery_percent < 30U) {
        show_toast("电量低于 30%，请先充电后再升级", 2600ULL);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }
    if (!hal_storage_is_mounted()) {
        show_toast("请先插入含 update.bin 的 TF 卡", 2200ULL);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }
    char up_path[PP_MAX_PATH], err[96] = { 0 };
    snprintf(up_path, sizeof(up_path), "%s/update.bin", hal_sdcard_root());
    FILE *fu = fopen(up_path, "rb");
    if (!fu) {
        snprintf(up_path, sizeof(up_path), "%s/pico-os-app.bin", hal_sdcard_root());
        fu = fopen(up_path, "rb");
    }
    if (!fu) {
        show_toast("未在 TF 卡根目录找到 update.bin", 2400ULL);
        paint_current_view(EPD_REFRESH_FAST_DU, false);
        return;
    }
    fclose(fu);
    // 升级重启前先落盘当前书进度与系统配置，并即时局刷提示防止用户误以为卡死断电。
    // Persist active book progress & config and show an on-screen toast before blocking OTA flash writes.
    save_active_book_progress();
    (void)pp_store_save_config(&s_app.cfg);
    show_toast("正在升级固件，请勿断电…", 15000ULL);
    paint_current_view(EPD_REFRESH_FAST_DU, false);
    if (!hal_ota_apply_local_file(up_path, err, sizeof(err))) {
        char msg[96];
        snprintf(msg, sizeof(msg), "离线升级失败：%s", err[0] ? err : "校验错误");
        show_toast(msg, 2600ULL);
        paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
    }
}

static void exit_settings_to_return_view(void) {
    s_app.show_credits      = false;
    s_app.reset_prefs_armed = false;
    if (s_app.settings_return_view == PP_VIEW_READER && s_app.doc) {
        resume_reader_view_timing();
        s_app.view = PP_VIEW_READER;
    } else {
        scan_library_dir();
        s_app.view = PP_VIEW_LIBRARY;
    }
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void cycle_setting_row_ex(int row, int prev_focus) {
    if (row == 7) {
        exit_settings_to_return_view();
        return;
    }
    if (row == 6) {
        // 原地弹出「开源致谢」卡片，关闭后返回设置页。
        // Open the Open-Source Credits overlay over Settings so dismissing returns cleanly.
        s_app.reset_prefs_armed = false;
        s_app.show_credits = true;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
        return;
    }

    if (s_app.setting_page == 2) {
        bool disarmed_reset = false;
        if (row != 5 && s_app.reset_prefs_armed) {
            s_app.reset_prefs_armed = false;
            disarmed_reset = true;
        }
        if (row == 0) {
            s_app.cfg.auto_rotate = !s_app.cfg.auto_rotate;
            s_app.auto_rot_pending = false;
            hal_sensor_set_auto_rotate(s_app.cfg.auto_rotate);
        } else if (row == 1) {
            s_app.cfg.charge_led_enabled = !s_app.cfg.charge_led_enabled;
            (void)hal_pmu_set_charge_led(s_app.cfg.charge_led_enabled);
        } else if (row == 2) {
            s_app.cfg.wifi_pin_required = !s_app.cfg.wifi_pin_required;
            hal_wifi_portal_set_pin_required(s_app.cfg.wifi_pin_required);
        } else if (row == 3) {
            s_app.cfg.cbz_rtl_manga = !s_app.cfg.cbz_rtl_manga;
        } else if (row == 4) {
            static const int16_t tz_presets[] = { 480, 540, 0, -300, -480 };
            int idx = 0;
            for (int k = 0; k < 5; ++k) {
                if (tz_presets[k] == s_app.cfg.tz_offset_min) {
                    idx = (k + 1) % 5;
                    break;
                }
            }
            s_app.cfg.tz_offset_min = tz_presets[idx];
            hal_pmu_set_timezone(s_app.cfg.tz_offset_min);
            refresh_pmu_snapshot_ex(true);
        } else if (row == 5) {
            if (!s_app.reset_prefs_armed) {
                s_app.reset_prefs_armed = true;
                show_toast("再点一次确认重置（保留书库、ORD-1 记录、Wi-Fi 与 VCOM）", 2600ULL);
                if (prev_focus >= 0 && prev_focus != row) {
                    paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
                } else {
                    paint_settings_rows_partial(row, 6);
                }
                return;
            }
            s_app.reset_prefs_armed = false;
            pp_config_set_defaults(&s_app.cfg);
            s_app.cfg.first_boot_done = true;
            s_app.selected_font_idx   = 0;
            pp_font_reset_to_builtin();
            pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);
            pp_font_clear_glyph_cache();
            hal_display_set_orientation(s_app.cfg.orientation);
            hal_display_set_dark_mode(s_app.cfg.dark_mode);
            hal_display_set_gray8_mode(s_app.cfg.gray8_fast_mode);
            hal_pmu_set_timezone(s_app.cfg.tz_offset_min);
            (void)hal_pmu_set_charge_led(s_app.cfg.charge_led_enabled);
            hal_wifi_portal_set_pin_required(s_app.cfg.wifi_pin_required);
            hal_sensor_set_auto_rotate(s_app.cfg.auto_rotate);
            (void)pp_store_save_config(&s_app.cfg);
            // 若后台仍有打开书籍，立即按默认版式与屏幕方向重排，避免返回正文时错乱。
            // Relayout active book under default style & orientation so returning to Reader is clean.
            if (s_app.doc) {
                (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                             &s_app.cfg, &s_app.cur_page);
                sync_page_excerpt_underlines();
            }
            show_toast("✓ 已恢复默认偏好（书库、摘录与 Wi-Fi 均已保留）", 2400ULL);
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        paint_settings_rows_partial_ex(row, prev_focus, disarmed_reset ? 5 : -1, false);
        (void)pp_store_save_config(&s_app.cfg);
        return;
    }

    s_app.reset_prefs_armed = false;
    if (s_app.setting_page == 1) {
        bool need_full = false;
        if (row == 0) {
            s_app.cfg.dark_mode = !s_app.cfg.dark_mode;
            hal_display_set_dark_mode(s_app.cfg.dark_mode);
            need_full = true;
        } else if (row == 1) {
            s_app.cfg.gray8_fast_mode = !s_app.cfg.gray8_fast_mode;
            hal_display_set_gray8_mode(s_app.cfg.gray8_fast_mode);
        } else if (row == 2) {
            s_app.cfg.sleep_power_mode = (uint8_t)((s_app.cfg.sleep_power_mode + 1U) % PP_SLEEP_POWER_MODE_COUNT);
        } else if (row == 3) {
            s_app.cfg.boot_anim_enabled = !s_app.cfg.boot_anim_enabled;
        } else if (row == 4) {
            s_app.cfg.power_key_page_turn = !s_app.cfg.power_key_page_turn;
        } else if (row == 5) {
            int removed = pp_store_clear_visual_caches();
            char msg[80];
            snprintf(msg, sizeof(msg), removed > 0 ? "已清理 %d 个锁屏/封面缓存文件" : "锁屏与封面缓存已是空的", removed);
            show_toast(msg, 2200ULL);
            paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            return;
        }
        if (need_full) {
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
        } else {
            paint_settings_rows_partial(prev_focus, row);
        }
        (void)pp_store_save_config(&s_app.cfg);
        return;
    }

    if (row == 0) {
        start_wifi_transfer_view();
        return;
    }
    if (row == 1) {
        static const uint8_t freqs[] = { 5, 10, 20, 0 };
        int idx = 0;
        for (int i = 0; i < 4; ++i) if (freqs[i] == s_app.cfg.gc16_every_n_pages) idx = (i + 1) % 4;
        s_app.cfg.gc16_every_n_pages = freqs[idx];
    } else if (row == 2) {
        s_app.cfg.cjk_enhance_mode = (uint8_t)((s_app.cfg.cjk_enhance_mode + 1U) % 3U);
        if (s_app.doc) {
            (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                         &s_app.cfg, &s_app.cur_page);
            sync_page_excerpt_underlines();
        }
    } else if (row == 3) {
        static const uint8_t mins[] = { 5, 15, 30, 0 };
        int idx = 0;
        for (int i = 0; i < 4; ++i) if (mins[i] == s_app.cfg.sleep_timeout_min) idx = (i + 1) % 4;
        s_app.cfg.sleep_timeout_min = mins[idx];
    } else if (row == 4) {
        s_app.cfg.sleep_screen_style = (uint8_t)((s_app.cfg.sleep_screen_style + 1U) % PP_SLEEP_STYLE_COUNT);
    } else if (row == 5) {
        // 原地弹出上手导览，关闭后返回设置页（不跳转正文）。
        // Replay onboarding overlay directly over Settings so dismissing returns to Settings.
        s_app.show_onboarding = true;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
        return;
    }
    // 先局部快刷更新变更行与旧焦点行，再写入配置，显著压低设置点击响应延迟。
    // Paint changed & old-focus rows partially first, then persist config for snappier Settings feedback.
    paint_settings_rows_partial_ex(row, prev_focus, -1, false);
    (void)pp_store_save_config(&s_app.cfg);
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
    pause_reader_view_timing();
    flush_reading_stats(false);
    refresh_pmu_snapshot();
    (void)pp_store_load_stats_overview(&s_app.pmu, &s_app.stats_ov);
    s_app.excerpt_count     = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
    s_app.excerpt_page      = 0;
    s_app.excerpt_focus_idx = 0;
    s_app.stats_tab         = initial_tab;
    s_app.stats_return_view = return_view;
    s_app.view              = PP_VIEW_READING_STATS;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void open_chapter_search_with_term(const char *raw_term) {
    pause_reader_view_timing();
    s_app.search_query[0] = '\0';
    if (raw_term && raw_term[0]) {
        // 去除首尾空白与书名号/标点，按 UTF-8 码点边界安全拷贝至检索框。
        // Trim leading/trailing whitespace & punctuation and copy on UTF-8 codepoint boundaries.
        const char *p = raw_term;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        size_t out = 0;
        while (*p) {
            const char *prev = p;
            uint32_t cp = pp_utf8_next(&p);
            if (!cp || cp == '\r' || cp == '\n') break;
            if (out == 0 && pp_cjk_is_line_start_forbidden(cp)) continue;
            size_t clen = (size_t)(p - prev);
            if (out + clen >= sizeof(s_app.search_query)) break;
            memcpy(s_app.search_query + out, prev, clen);
            out += clen;
        }
        s_app.search_query[out] = '\0';
    }
    run_chapter_search();
    s_app.view = PP_VIEW_CHAPTER_SEARCH;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
}

static void open_dict_popover_at_glyph(int gidx) {
    if (!s_app.doc || s_app.cur_page.glyph_count == 0) return;
    if (gidx < 0 || gidx >= (int)s_app.cur_page.glyph_count) gidx = 0;
    pause_reader_view_timing();

    // 若 TF 卡就绪但尚未扫描 /Dicts（例如插卡晚于开机），查词前自动补扫一次。
    // Lazily scan /sdcard/Dicts if SD became ready after boot and hasn't been scanned yet.
    pp_dict_status_t dstat;
    pp_dict_get_status(&dstat);
    if (!dstat.sd_scanned && hal_storage_is_mounted() && !s_app.safe_mode_active) {
        char dicts_dir[PP_MAX_PATH];
        snprintf(dicts_dir, sizeof(dicts_dir), "%s/Dicts", hal_sdcard_root());
        pp_dict_reload_external(dicts_dir);
    }

    s_app.long_press_glyph = gidx;
    memset(&s_app.dict_res, 0, sizeof(s_app.dict_res));
    (void)pp_dict_lookup_on_page(&s_app.cur_page, gidx, &s_app.dict_res);
    s_app.view = PP_VIEW_DICT_POPOVER;
    paint_current_view(EPD_REFRESH_FAST_DU, false);
    // 刷屏结束后启动 450ms 防回弹保护窗：拦截长按抬指瞬间或刷屏期残留轻触导致词典自动关闭。
    // Start a 450ms post-paint guard so lift bounce or queued taps during refresh cannot auto-dismiss.
    s_app.dict_dismiss_guard_until_ms = hal_uptime_ms() + 450ULL;
}

static void open_excerpt_popover_at_glyph(int seed_glyph) {
    if (!s_app.doc || s_app.cur_page.glyph_count == 0) return;
    pause_reader_view_timing();
    flush_reading_stats(false);
    s_app.excerpt_count = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);

    if (seed_glyph < 0 || seed_glyph >= (int)s_app.cur_page.glyph_count) seed_glyph = 0;
    s_app.long_press_glyph = seed_glyph;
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
        invalidate_book_excerpt_cache();
        sync_page_excerpt_underlines();
        int total_all = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
        char msg[80];
        snprintf(msg, sizeof(msg), "✓ 已摘录金句（共 %d 条）", total_all);
        show_toast(msg, 1800ULL);
    }
    resume_reader_view_timing();
    s_app.view = PP_VIEW_READER;
    paint_current_view(reader_restore_refresh_mode(), false);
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
        if (!pp_store_load_progress(ex->book_crc32, &saved) || !saved.book_path[0]) {
            show_toast("未找到原文书籍", 2000ULL);
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        // 先恢复目标书原有阅读进度（不提前落盘），使紧随其后的 jump_to_anchor 将真实旧进度记入 jump_undo。
        // Open target book at its saved reading position first so jump_to_anchor records real undo state.
        if (!open_book_at_path_ex(saved.book_path, true, true)) {
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
    }
    if (s_app.doc) {
        (void)pp_book_jump_to_anchor(s_app.doc, ex->spine_index, ex->block_index, ex->offset,
                                     hal_display_width(), hal_display_height(),
                                     &s_app.cfg, &s_app.jump_undo, &s_app.cur_page);
        sync_page_excerpt_underlines();
        save_active_book_progress_ex(!same_book);
        resume_reader_view_timing();
        s_app.view = PP_VIEW_READER;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
    }
}

static void toggle_library_unread_filter(void) {
    s_app.lib_filter_favorite = false;
    s_app.lib_filter_unread   = !s_app.lib_filter_unread;
    s_app.lib_page            = 0;
    s_app.lib_focus_idx       = 0;
    rebuild_library_view();
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void toggle_library_favorite_filter(void) {
    s_app.lib_filter_unread   = false;
    s_app.lib_filter_favorite = !s_app.lib_filter_favorite;
    if (s_app.lib_filter_favorite && s_app.lib_fav_count > 0) {
        // 用户主动切换「仅收藏」时按需补齐尚未哈希书籍与子目录的收藏标记，避免日常开机全盘哈希。
        // Lazily resolve unhashed book and folder favorite flags only when user activates Favorites filter.
        for (int i = 0; i < s_app.lib_count; ++i) {
            lib_item_t *it = &s_app.lib_items[i];
            if (it->is_builtin) continue;
            if (it->is_dir) {
                char sub_rel[PP_MAX_PATH];
                if (s_app.cur_rel_dir[0]) snprintf(sub_rel, sizeof(sub_rel), "%s/%s", s_app.cur_rel_dir, it->name);
                else snprintf(sub_rel, sizeof(sub_rel), "%s", it->name);
                inspect_folder_books(it->full_path, sub_rel, NULL, 0,
                                     s_app.lib_fav_crcs, s_app.lib_fav_count, true,
                                     NULL, NULL, &it->sub_fav_count, &it->has_subdirs);
                continue;
            }
            if (it->is_favorite) continue;
            if (it->crc32 == 0U) it->crc32 = pp_store_book_crc32(it->full_path);
            for (int k = 0; k < s_app.lib_fav_count; ++k) {
                if (s_app.lib_fav_crcs[k] == it->crc32) {
                    it->is_favorite = true;
                    break;
                }
            }
        }
    }
    s_app.lib_page            = 0;
    s_app.lib_focus_idx       = 0;
    rebuild_library_view();
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void cycle_library_sort_mode(void) {
    static const char *const k_sort_toast[PP_LIB_SORT_COUNT] = {
        "排序：默认状态分组",
        "排序：最近阅读优先",
        "排序：阅读进度优先",
        "排序：最近添加优先",
        "排序：按书名排序",
    };
    s_app.cfg.lib_sort_mode = (uint8_t)((s_app.cfg.lib_sort_mode + 1U) % PP_LIB_SORT_COUNT);
    if (s_app.lib_count > 1) {
        qsort(s_app.lib_items, (size_t)s_app.lib_count, sizeof(lib_item_t), cmp_lib_items);
    }
    s_app.lib_page      = 0;
    s_app.lib_focus_idx = 0;
    rebuild_library_view();
    show_toast(k_sort_toast[s_app.cfg.lib_sort_mode % PP_LIB_SORT_COUNT], 1600ULL);
    paint_current_view(EPD_REFRESH_FAST_DU, false);
    (void)pp_store_save_config(&s_app.cfg);
}

static void toggle_library_row_favorite(int view_idx) {
    if (view_idx < 0 || view_idx >= s_app.lib_view_count) return;
    lib_item_t *it = &s_app.lib_items[s_app.lib_view_idx[view_idx]];
    if (it->is_dir) return;
    if (it->crc32 == 0U) it->crc32 = pp_store_book_crc32(it->full_path);
    if (it->crc32 == 0U) return;
    it->is_favorite = pp_store_toggle_favorite(it->crc32);
    char msg[96];
    snprintf(msg, sizeof(msg), it->is_favorite ? "★ 已收藏《%s》" : "已取消收藏《%s》", it->display);
    show_toast(msg, 1800ULL);
    if (s_app.lib_filter_favorite) {
        rebuild_library_view();
    }
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void step_library_page(int delta) {
    lib_layout_t L;
    compute_library_layout(hal_display_width(), hal_display_height(), &L);
    int total_pages = (s_app.lib_view_count + L.per_page - 1) / L.per_page;
    if (total_pages < 1) total_pages = 1;
    int next_p = s_app.lib_page + delta;
    if (next_p < 0 || next_p >= total_pages) return;
    s_app.lib_page = next_p;
    s_app.lib_focus_idx = (s_app.has_resume_card ? 1 : 0) + s_app.lib_page * L.per_page;
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

static void step_toc_page(int delta) {
    int n_ch     = pp_book_chapter_count(s_app.doc);
    int per_page = (hal_display_height() < 800) ? 4 : 8;
    int total_pages = (n_ch + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;
    int cur_p  = s_app.toc_focus_idx / per_page;
    int next_p = cur_p + delta;
    if (next_p < 0 || next_p >= total_pages) return;
    s_app.toc_focus_idx = next_p * per_page;
    if (s_app.toc_focus_idx >= n_ch) s_app.toc_focus_idx = n_ch - 1;
    paint_current_view(EPD_REFRESH_FAST_DU, false);
}

/* ---- 统一输入事件状态机分发 / Unified Event State Machine ---- */

static bool view_has_custom_key1_long(pp_view_t v) {
    return v == PP_VIEW_READER ||
           v == PP_VIEW_FONT_SETTINGS ||
           v == PP_VIEW_LIBRARY ||
           v == PP_VIEW_EXCERPT_POPOVER ||
           v == PP_VIEW_TOC ||
           v == PP_VIEW_READING_STATS;
}

static void handle_key_event(uint8_t key_id, bool is_long) {
    if (s_app.view == PP_VIEW_LOW_BATTERY_CUTOFF) {
        return; // 临界低电关机保护态禁止任何按键绕过 / Ignore all keys during critical battery cutoff
    }

    if (key_id == HAL_KEY_POWER) {
        if (s_app.view == PP_VIEW_SLEEP) {
            hal_pmu_set_wake_led(true);
            hal_display_set_dark_mode(s_app.cfg.dark_mode);
            if (hal_storage_is_mounted()) {
                pp_font_resume_files();
            }
            if (active_book_lost_after_wake()) {
                close_active_book_clean();
                scan_library_dir();
                s_app.prev_view_before_sleep = PP_VIEW_LIBRARY;
                show_toast("存储已移除，已返回书架", 2200ULL);
            }
            paint_wake_hint_badge();
            s_app.view = s_app.prev_view_before_sleep;
            if (s_app.view == PP_VIEW_READER) {
                s_app.read_tick_ms = hal_uptime_ms();
            }
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            hal_pmu_set_wake_led(false);
        } else if (s_app.view == PP_VIEW_READER && !s_app.show_onboarding &&
                   s_app.cfg.power_key_page_turn) {
            // 阅读页开启「侧边电源键翻页」时：短按翻下一页，长按立即休眠锁屏。
            // When power_key_page_turn is enabled in Reader: short press turns next page, long press sleeps.
            if (is_long) {
                enter_sleep_flow();
            } else {
                perform_reader_page_turn(1);
            }
        } else if (is_long) {
            prepare_for_power_transition(false);
            pp_book_suspend_file(s_app.doc);
            pp_font_suspend_files();
            hal_pmu_power_off();
        } else {
            enter_sleep_flow();
        }
        return;
    }

    if (s_app.view == PP_VIEW_SLEEP) {
        return; // 深睡锁屏严禁电容键误触唤醒 / Ignore capacitive keys during sleep
    }

    if (s_app.show_onboarding) {
        s_app.show_onboarding     = false;
        s_app.cfg.first_boot_done = true;
        (void)pp_store_save_config(&s_app.cfg);
        // 若在导览蒙版中长按 KEY2，直接执行全局逃生回书架。
        // If user holds KEY2 during onboarding, dismiss and proceed directly to Global Escape.
        if (!(key_id == HAL_KEY_2 && is_long && s_app.view != PP_VIEW_LIBRARY)) {
            epd_refresh_mode_t rmode = (s_app.view == PP_VIEW_SETTINGS)
                ? EPD_REFRESH_PARTIAL_GC16 : reader_restore_refresh_mode();
            paint_current_view(rmode, false);
            return;
        }
    }

    if (s_app.show_credits) {
        s_app.show_credits = false;
        // 若在开源致谢页中长按 KEY2，直接执行全局逃生回书架。
        // If user holds KEY2 inside Credits, dismiss and proceed to Global Escape.
        if (!(key_id == HAL_KEY_2 && is_long && s_app.view != PP_VIEW_LIBRARY)) {
            paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            return;
        }
    }

    // 全局逃生红线：除书架自身外（书架长按 KEY2 进设置），任意视图长按 KEY2 一键回书架！
    // Global Escape Rule: Holding KEY2 from any non-Library view returns straight to Bookshelf!
    if (key_id == HAL_KEY_2 && is_long && s_app.view != PP_VIEW_LIBRARY) {
        if (s_app.view == PP_VIEW_FONT_SETTINGS) {
            apply_font_panel_changes();
        }
        if (s_app.view == PP_VIEW_WIFI_TRANSFER) { stop_wifi_transfer_view(); return; }
        if (s_app.view == PP_VIEW_USB_MSC)       { stop_usb_msc_view(); return; }
        close_active_book_clean();
        scan_library_dir();
        s_app.view = PP_VIEW_LIBRARY;
        s_app.lib_key2_guard_until_ms = hal_uptime_ms() + 350ULL;
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
        return;
    }

    // 全局快捷清残影：未定义专属逻辑左键长按语义的视图（非传书/U 盘模式）长按逻辑左键执行整屏 GC16 清残影。
    // Global ghosting clear on logical-left long-press for views without dedicated left-long semantics.
    if (map_key_to_step(key_id) < 0 && is_long &&
        s_app.view != PP_VIEW_WIFI_TRANSFER && s_app.view != PP_VIEW_USB_MSC &&
        !view_has_custom_key1_long(s_app.view)) {
        paint_current_view(EPD_REFRESH_FULL_GC16, false);
        return;
    }

    switch (s_app.view) {
        case PP_VIEW_READER: {
            if (key_id == HAL_KEY_2) {
                pause_reader_view_timing();
                flush_pending_progress_if_dirty();
                s_app.view = PP_VIEW_READER_MENU;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
                return;
            }
            int dir = map_key_to_step(key_id);
            if (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ && s_app.cfg.cbz_rtl_manga) {
                dir = -dir;
            }
            if (is_long) {
                int target_ch = pp_book_current_chapter_index(s_app.doc) + dir;
                if (pp_book_jump_chapter(s_app.doc, target_ch, hal_display_width(), hal_display_height(),
                                         &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    sync_page_excerpt_underlines();
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                    save_active_book_progress();
                    s_app.prefetch_pending = true;
                } else {
                    // 已在首章/末章边界无法切章时退化为整屏 GC16 清残影。
                    // At chapter boundaries, fall back to a full GC16 ghosting clear.
                    s_app.flips_since_gc16 = 0;
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                }
            } else {
                perform_reader_page_turn(dir);
            }
            break;
        }

        case PP_VIEW_READER_MENU:
            if (key_id == HAL_KEY_2) {
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            } else if (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ) {
                s_app.cfg.cbz_rtl_manga = !s_app.cfg.cbz_rtl_manga;
                (void)pp_store_save_config(&s_app.cfg);
                show_toast(s_app.cfg.cbz_rtl_manga ? "已切为日漫左翻 (RTL)" : "已切为常规右翻 (LTR)", 1600ULL);
                paint_current_view(EPD_REFRESH_FAST_DU, true);
            } else {
                int delta = map_key_to_step(key_id) * 2;
                int nsz = (int)s_app.cfg.style.font_size_px + delta;
                if (nsz < PP_BODY_FONT_MIN_PX) nsz = PP_BODY_FONT_MIN_PX;
                if (nsz > PP_BODY_FONT_MAX_PX) nsz = PP_BODY_FONT_MAX_PX;
                if (nsz != (int)s_app.cfg.style.font_size_px) {
                    s_app.cfg.style.font_size_px = (uint8_t)nsz;
                    s_app.cfg.active_preset      = -1;
                    (void)pp_store_save_config(&s_app.cfg);
                    (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                                 &s_app.cfg, &s_app.cur_page);
                    sync_page_excerpt_underlines();
                    paint_current_view(reader_restore_refresh_mode(), false);
                }
            }
            break;

        case PP_VIEW_FONT_SETTINGS:
            if (key_id == HAL_KEY_2) {
                // KEY2 长按已由顶部全局逃生红线统一应用并回书架；此处仅处理短按循环选项或激活返回。
                // KEY2 long-press is handled by Global Escape above; short-press cycles row or activates Back.
                cycle_font_panel_row(s_app.font_focus_row, -1);
            } else if (map_key_to_step(key_id) < 0 && is_long) {
                s_app.font_panel_tab = (uint8_t)(1U - s_app.font_panel_tab);
                s_app.font_focus_row = 0;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            } else if (map_key_to_step(key_id) > 0 && is_long) {
                int cur_p = (s_app.cfg.active_preset >= 0 && s_app.cfg.active_preset < PP_PRESET_COUNT)
                    ? s_app.cfg.active_preset : -1;
                int np = (cur_p + 1) % PP_PRESET_COUNT;
                apply_preset_slot(np);
            } else {
                int old_row = (int)s_app.font_focus_row;
                int step = map_key_to_step(key_id);
                s_app.font_focus_row = (uint8_t)((s_app.font_focus_row + 6 + step) % 6);
                paint_font_panel_partial(false, false, old_row, (int)s_app.font_focus_row);
            }
            break;

        case PP_VIEW_FOOTNOTE_POPOVER:
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
            break;

        case PP_VIEW_BOOK_FINISHED_POPOVER:
            if (key_id == HAL_KEY_2 || map_key_to_step(key_id) > 0) {
                return_to_library_clean();
            } else {
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            }
            break;

        case PP_VIEW_DICT_POPOVER: {
            int step = map_key_to_step(key_id);
            if (key_id == HAL_KEY_2) {
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            } else if (is_long && step > 0) {
                char term[64] = { 0 };
                if (s_app.dict_res.found) {
                    snprintf(term, sizeof(term), "%s", s_app.dict_res.candidates[s_app.dict_res.active_idx].headword);
                } else if (s_app.long_press_glyph >= 0 && s_app.long_press_glyph < (int)s_app.cur_page.glyph_count) {
                    int end_g = s_app.long_press_glyph + 2;
                    if (end_g > (int)s_app.cur_page.glyph_count) end_g = (int)s_app.cur_page.glyph_count;
                    pp_typeset_extract_span_text(&s_app.cur_page, s_app.long_press_glyph, end_g, term, sizeof(term));
                }
                open_chapter_search_with_term(term);
            } else if (s_app.dict_res.found && step < 0) {
                if (s_app.dict_res.active_idx + 1 < s_app.dict_res.count) {
                    s_app.dict_res.active_idx++;
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                } else {
                    show_toast("已缩至最短词条", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                }
            } else if (s_app.dict_res.found && step > 0) {
                if (s_app.dict_res.active_idx > 0) {
                    s_app.dict_res.active_idx--;
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                } else {
                    show_toast("已扩至最长词条", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                }
            } else {
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            }
            break;
        }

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
                if (s_app.stats_tab == 1 && s_app.excerpt_count > 0 &&
                    s_app.excerpt_focus_idx >= 0 && s_app.excerpt_focus_idx < s_app.excerpt_count) {
                    jump_to_saved_excerpt(&s_app.excerpt_list[s_app.excerpt_focus_idx]);
                    break;
                }
                if (s_app.stats_return_view == PP_VIEW_READER && s_app.doc) {
                    sync_page_excerpt_underlines();
                    resume_reader_view_timing();
                    s_app.view = PP_VIEW_READER;
                } else {
                    scan_library_dir();
                    s_app.view = PP_VIEW_LIBRARY;
                }
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (is_long || s_app.stats_tab == 0) {
                s_app.stats_tab = (uint8_t)(1U - s_app.stats_tab);
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            } else if (s_app.excerpt_count > 0) {
                int step = map_key_to_step(key_id);
                int per_page = (hal_display_height() < 800) ? 2 : 4;
                s_app.excerpt_focus_idx = (s_app.excerpt_focus_idx + s_app.excerpt_count + step) % s_app.excerpt_count;
                s_app.excerpt_page      = s_app.excerpt_focus_idx / per_page;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            }
            break;

        case PP_VIEW_IMAGE_LIGHTBOX:
            if (key_id == HAL_KEY_2) {
                resume_reader_view_timing();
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
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (n_ch > 0) {
                int step = map_key_to_step(key_id);
                if (is_long) s_app.toc_focus_idx = (step < 0) ? 0 : (n_ch - 1);
                else s_app.toc_focus_idx = (s_app.toc_focus_idx + n_ch + step) % n_ch;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            }
            break;
        }

        case PP_VIEW_CHAPTER_SEARCH:
            if (key_id == HAL_KEY_2) {
                if (s_app.search_hit_count > 0 && s_app.search_focus_idx < s_app.search_hit_count) {
                    const pp_search_hit_t *hit = &s_app.search_hits[s_app.search_focus_idx];
                    if (pp_book_jump_to_anchor(s_app.doc, hit->spine_index, hit->block_index, hit->offset,
                                               hal_display_width(), hal_display_height(),
                                               &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                        sync_page_excerpt_underlines();
                        save_active_book_progress();
                    }
                }
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (s_app.search_hit_count > 0) {
                int step = map_key_to_step(key_id);
                s_app.search_focus_idx = (s_app.search_focus_idx + s_app.search_hit_count + step) % s_app.search_hit_count;
                chapter_search_layout_t L;
                compute_chapter_search_layout(hal_display_width(), hal_display_height(), &L);
                s_app.search_hit_page = s_app.search_focus_idx / L.per_page;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            }
            break;

        case PP_VIEW_LIBRARY: {
            int total = s_app.lib_view_count + (s_app.has_resume_card ? 1 : 0);
            if (key_id == HAL_KEY_2) {
                if (is_long) {
                    s_app.settings_return_view = PP_VIEW_LIBRARY;
                    s_app.setting_page         = 0;
                    s_app.setting_focus_idx    = 0;
                    s_app.reset_prefs_armed    = false;
                    s_app.view = PP_VIEW_SETTINGS;
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else if (hal_uptime_ms() < s_app.lib_key2_guard_until_ms) {
                    // 刚通过长按 KEY2 返回书架的防回弹保护窗，忽略紧随其后的短按。
                    // Ignore accidental KEY2 short bounce right after returning via KEY2 long-press.
                    return;
                } else if (s_app.has_resume_card && s_app.lib_focus_idx == 0) {
                    if (open_book_at_path(s_app.resume_anchor.book_path, true)) {
                        paint_current_view(EPD_REFRESH_FULL_GC16, false);
                    } else {
                        paint_current_view(EPD_REFRESH_FAST_DU, false);
                    }
                } else {
                    int idx = s_app.has_resume_card ? (s_app.lib_focus_idx - 1) : s_app.lib_focus_idx;
                    if (idx >= 0 && idx < s_app.lib_view_count) {
                        const lib_item_t *it = &s_app.lib_items[s_app.lib_view_idx[idx]];
                        if (it->is_dir) {
                            char next_rel[PP_MAX_PATH];
                            if (s_app.cur_rel_dir[0]) snprintf(next_rel, sizeof(next_rel), "%s/%s", s_app.cur_rel_dir, it->name);
                            else snprintf(next_rel, sizeof(next_rel), "%s", it->name);
                            strncpy(s_app.cur_rel_dir, next_rel, sizeof(s_app.cur_rel_dir) - 1);
                            s_app.lib_focus_idx = 0;
                            s_app.lib_page      = 0;
                            scan_library_dir();
                            paint_current_view(EPD_REFRESH_FULL_GC16, false);
                        } else if (open_book_at_path(it->full_path, true)) {
                            paint_current_view(EPD_REFRESH_FULL_GC16, false);
                        } else {
                            paint_current_view(EPD_REFRESH_FAST_DU, false);
                        }
                    }
                }
            } else if (map_key_to_step(key_id) < 0 && is_long) {
                if (s_app.cur_rel_dir[0]) {
                    char *slash = strrchr(s_app.cur_rel_dir, '/');
                    if (slash) *slash = '\0'; else s_app.cur_rel_dir[0] = '\0';
                    s_app.lib_focus_idx = 0;
                    s_app.lib_page      = 0;
                    scan_library_dir();
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else {
                    open_reading_stats_view(PP_VIEW_LIBRARY, 0);
                }
            } else if (map_key_to_step(key_id) > 0 && is_long) {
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
                cycle_setting_row_ex(s_app.setting_focus_idx, -1);
            } else if (map_key_to_step(key_id) > 0 && is_long) {
                s_app.setting_page      = (uint8_t)((s_app.setting_page + 1U) % 3U);
                s_app.setting_focus_idx = 0;
                s_app.reset_prefs_armed = false;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else {
                int old_focus = (int)s_app.setting_focus_idx;
                int step = map_key_to_step(key_id);
                bool disarmed = s_app.reset_prefs_armed;
                s_app.reset_prefs_armed = false;
                s_app.setting_focus_idx = (uint8_t)((s_app.setting_focus_idx + 8 + step) % 8);
                paint_settings_rows_partial_ex(old_focus, (int)s_app.setting_focus_idx,
                                               (disarmed && s_app.setting_page == 2) ? 5 : -1, false);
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
        epd_refresh_mode_t rmode = (s_app.view == PP_VIEW_SETTINGS)
            ? EPD_REFRESH_PARTIAL_GC16 : reader_restore_refresh_mode();
        paint_current_view(rmode, false);
        return;
    }

    if (s_app.show_credits) {
        s_app.show_credits = false;
        paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
        return;
    }

    if (s_app.view == PP_VIEW_LIBRARY) {
        lib_layout_t L;
        compute_library_layout((uint16_t)cw, (uint16_t)ch, &L);

        // 若存在顶部安全恢复横幅且用户轻触横幅区，关闭横幅并立即重绘对齐坐标。
        // Dismiss Crash Guard banner cleanly if tapped directly so layout stays synced.
        if (s_app.banner_msg[0] && y >= L.top_h && y < L.top_h + 58) {
            s_app.banner_msg[0] = '\0';
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }

        // 顶栏按钮：右侧 [设置]、[阅读记录]、[仅未读]，左侧子目录返回上级
        if (y < L.top_h) {
            if (rect_contains(L.btn_settings, x, y) || (x >= L.btn_settings.x - 4 && x < L.btn_settings.x + L.btn_settings.w + 4)) {
                s_app.settings_return_view = PP_VIEW_LIBRARY;
                s_app.setting_page         = 0;
                s_app.setting_focus_idx    = 0;
                s_app.reset_prefs_armed    = false;
                s_app.view = PP_VIEW_SETTINGS;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            if (L.btn_stats.w > 0 && x >= L.btn_stats.x - 4 && x < L.btn_stats.x + L.btn_stats.w + 4) {
                open_reading_stats_view(PP_VIEW_LIBRARY, 0);
                return;
            }
            if (L.btn_filter.w > 0 && x >= L.btn_filter.x - 4 && x < L.btn_filter.x + L.btn_filter.w + 4) {
                toggle_library_unread_filter();
                return;
            }
            int back_max_x = (L.btn_filter.w > 0) ? (L.btn_filter.x - 16) : (L.btn_settings.x - 16);
            if (s_app.cur_rel_dir[0] && x < back_max_x) {
                char *slash = strrchr(s_app.cur_rel_dir, '/');
                if (slash) *slash = '\0'; else s_app.cur_rel_dir[0] = '\0';
                s_app.lib_focus_idx = 0;
                s_app.lib_page      = 0;
                scan_library_dir();
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            return;
        }

        // 底栏专属分页与排序/收藏：[◀ 上页] [排序] | X/Y | [★ 收藏] [下页 ▶]
        if (y >= L.footer_y) {
            if (rect_contains(L.btn_sort, x, y)) {
                cycle_library_sort_mode();
            } else if (rect_contains(L.btn_fav, x, y)) {
                toggle_library_favorite_filter();
            } else if (rect_contains(L.btn_prev_page, x, y) || x < L.btn_sort.x) {
                step_library_page(-1);
            } else if (rect_contains(L.btn_next_page, x, y) || x >= L.btn_fav.x + L.btn_fav.w) {
                step_library_page(1);
            }
            return;
        }

        if (s_app.has_resume_card && y >= L.resume_y && y < L.resume_y + L.resume_h + 10) {
            if (open_book_at_path(s_app.resume_anchor.book_path, true)) {
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else {
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (s_app.empty_sd_card && y >= L.empty_y && y < L.empty_y + L.empty_h + 16) {
            if (x < cw / 2) start_wifi_transfer_view();
            else start_usb_msc_view();
            return;
        }

        if (L.row_h > 0 && y >= L.list_y && y < L.footer_y) {
            int r = (y - L.list_y) / L.row_h;
            int idx = s_app.lib_page * L.per_page + r;
            if (r >= 0 && r < L.per_page && idx >= 0 && idx < s_app.lib_view_count) {
                const lib_item_t *it = &s_app.lib_items[s_app.lib_view_idx[idx]];
                if (it->is_dir) {
                    char next_rel[PP_MAX_PATH];
                    if (s_app.cur_rel_dir[0]) snprintf(next_rel, sizeof(next_rel), "%s/%s", s_app.cur_rel_dir, it->name);
                    else snprintf(next_rel, sizeof(next_rel), "%s", it->name);
                    strncpy(s_app.cur_rel_dir, next_rel, sizeof(s_app.cur_rel_dir) - 1);
                    s_app.lib_focus_idx = 0;
                    s_app.lib_page      = 0;
                    scan_library_dir();
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else {
                    s_app.lib_focus_idx = (s_app.has_resume_card ? 1 : 0) + idx;
                    if (open_book_at_path(it->full_path, true)) {
                        paint_current_view(EPD_REFRESH_FULL_GC16, false);
                    } else {
                        paint_current_view(EPD_REFRESH_FAST_DU, false);
                    }
                }
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_READER) {
        // 1. 优先命中页内脚注角标 (>=56x56 外扩热区)
        for (uint8_t i = 0; i < s_app.cur_page.footnote_count; ++i) {
            if (rect_contains(s_app.cur_page.footnotes[i].hitbox, x, y)) {
                const char *txt = pp_book_get_footnote(s_app.doc, s_app.cur_page.footnotes[i].footnote_id);
                if (txt && txt[0]) {
                    pause_reader_view_timing();
                    strncpy(s_app.active_footnote, txt, sizeof(s_app.active_footnote) - 1);
                    s_app.view = PP_VIEW_FOOTNOTE_POPOVER;
                    paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
                    return;
                }
            }
        }
        // 2. 普通书籍中区命中插图可进入灯箱；CBZ 中区保留呼出阅读菜单语义。
        // Open Lightbox for inline figures in books; preserve Reader Menu taps on CBZ center.
        bool is_cbz = (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ);
        if (!is_cbz && x >= cw / 4 && x <= (cw * 3) / 4) {
            for (uint8_t i = 0; i < s_app.cur_page.image_count; ++i) {
                const pp_placed_image_t *im = &s_app.cur_page.images[i];
                pp_rect_t ir = { im->x, im->y, (int16_t)im->w, (int16_t)im->h };
                if (rect_contains(ir, x, y)) {
                    pause_reader_view_timing();
                    s_app.lightbox_zip_idx = im->zip_entry_idx;
                    strncpy(s_app.lightbox_caption, im->caption, sizeof(s_app.lightbox_caption) - 1);
                    s_app.lightbox_zoom_2x = false;
                    s_app.view = PP_VIEW_IMAGE_LIGHTBOX;
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                    return;
                }
            }
        }
        // 3. 阅读页三段触控热区：左 25% / 中 50% / 右 25%（180° 左手与 CBZ 日漫左翻自动镜像）
        int flip_dir = 0;
        if (x < cw / 4) flip_dir = -1;
        else if (x > (cw * 3) / 4) flip_dir = 1;
        if (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L) flip_dir = -flip_dir;
        if (is_cbz && s_app.cfg.cbz_rtl_manga) {
            flip_dir = -flip_dir;
        }

        if (flip_dir != 0) {
            perform_reader_page_turn(flip_dir);
        } else {
            pause_reader_view_timing();
            flush_pending_progress_if_dirty();
            s_app.view = PP_VIEW_READER_MENU;
            paint_current_view(EPD_REFRESH_PARTIAL_GC16, true);
        }
        return;
    }

    if (s_app.view == PP_VIEW_FOOTNOTE_POPOVER) {
        resume_reader_view_timing();
        s_app.view = PP_VIEW_READER;
        paint_current_view(reader_restore_refresh_mode(), false);
        return;
    }

    if (s_app.view == PP_VIEW_BOOK_FINISHED_POPOVER) {
        book_finished_layout_t F;
        compute_book_finished_layout((uint16_t)cw, (uint16_t)ch, &F);
        if (rect_contains(F.btn_library, x, y)) {
            return_to_library_clean();
        } else if (y < F.py || rect_contains(F.btn_stay, x, y)) {
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
        }
        return;
    }

    if (s_app.view == PP_VIEW_DICT_POPOVER) {
        lookup_popover_layout_t P;
        compute_lookup_popover_layout((uint16_t)cw, (uint16_t)ch, false, &P);
        const bool in_guard = (hal_uptime_ms() < s_app.dict_dismiss_guard_until_ms);
        if (rect_contains(P.btn_close, x, y)) {
            if (in_guard && s_app.dict_open_has_pos &&
                abs((int)x - (int)s_app.dict_open_x) <= 64 &&
                abs((int)y - (int)s_app.dict_open_y) <= 64) {
                return;
            }
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
            return;
        }
        if (y < P.py) {
            // 保护窗内忽略正文区背景轻触，防止长按抬指回弹瞬间把词典浮层自动关掉。
            // Ignore backdrop dismiss taps during the post-open guard window after long-press.
            if (in_guard) {
                return;
            }
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
            return;
        }
        if (rect_contains(P.tab_excerpt, x, y)) {
            int seed = s_app.dict_res.found
                           ? s_app.dict_res.candidates[s_app.dict_res.active_idx].glyph_start
                           : s_app.long_press_glyph;
            open_excerpt_popover_at_glyph(seed);
            return;
        }
        if (rect_contains(P.btn_search, x, y)) {
            char term[64] = { 0 };
            if (s_app.dict_res.found) {
                snprintf(term, sizeof(term), "%s", s_app.dict_res.candidates[s_app.dict_res.active_idx].headword);
            } else if (s_app.long_press_glyph >= 0 && s_app.long_press_glyph < (int)s_app.cur_page.glyph_count) {
                int end_g = s_app.long_press_glyph + 2;
                if (end_g > (int)s_app.cur_page.glyph_count) end_g = (int)s_app.cur_page.glyph_count;
                pp_typeset_extract_span_text(&s_app.cur_page, s_app.long_press_glyph, end_g, term, sizeof(term));
            }
            open_chapter_search_with_term(term);
            return;
        }
        if (s_app.dict_res.found) {
            const pp_dict_match_t *cur = &s_app.dict_res.candidates[s_app.dict_res.active_idx];
            if (rect_contains(P.btn_shrink, x, y)) {
                if (s_app.dict_res.active_idx + 1 < s_app.dict_res.count) {
                    s_app.dict_res.active_idx++;
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                } else {
                    show_toast("已缩至最短词条", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                }
            } else if (rect_contains(P.btn_expand, x, y)) {
                if (s_app.dict_res.active_idx > 0) {
                    s_app.dict_res.active_idx--;
                    paint_current_view(EPD_REFRESH_FAST_DU, false);
                } else {
                    show_toast("已扩至最长词条", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                }
            } else if (rect_contains(P.btn_clip, x, y)) {
                char note[512];
                if (cur->phonetic[0]) {
                    snprintf(note, sizeof(note), "【%s】%s：%s", cur->headword, cur->phonetic, cur->definition);
                } else {
                    snprintf(note, sizeof(note), "【%s】：%s", cur->headword, cur->definition);
                }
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
                ex.offset       = (cur->glyph_start < s_app.cur_page.glyph_count)
                                      ? s_app.cur_page.glyphs[cur->glyph_start].byte_offset
                                      : anc.byte_offset;
                ex.char_len     = (uint16_t)(cur->glyph_end > cur->glyph_start
                                                 ? (cur->glyph_end - cur->glyph_start)
                                                 : 0);
                strncpy(ex.text, note, sizeof(ex.text) - 1);
                (void)pp_store_save_excerpt(&ex, &s_app.pmu);
                invalidate_book_excerpt_cache();
                sync_page_excerpt_underlines();
                show_toast("✓ 已记入摘录簿与 读书摘录.md", 1800ULL);
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            }
        } else if (rect_contains(P.btn_miss_to_exc, x, y)) {
            open_excerpt_popover_at_glyph(s_app.long_press_glyph);
        }
        return;
    }

    if (s_app.view == PP_VIEW_EXCERPT_POPOVER) {
        lookup_popover_layout_t P;
        compute_lookup_popover_layout((uint16_t)cw, (uint16_t)ch, true, &P);
        if (rect_contains(P.btn_close, x, y)) {
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
            return;
        }
        if (y < P.py) {
            // 轻触上方正文任意字句可立即重选对应句子；轻触留白处则关闭浮层返回正文。
            // Tapping any text glyph above re-selects that sentence; tapping margin closes popover.
            int gidx = pp_typeset_hit_glyph(&s_app.cur_page, x, y);
            if (gidx >= 0) {
                open_excerpt_popover_at_glyph(gidx);
            } else {
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            }
            return;
        }
        if (rect_contains(P.tab_dict, x, y)) {
            int seed = (s_app.long_press_glyph >= 0 && s_app.long_press_glyph < (int)s_app.cur_page.glyph_count)
                           ? s_app.long_press_glyph
                           : s_app.exc_sel_start;
            s_app.dict_open_has_pos = false;
            open_dict_popover_at_glyph(seed);
            return;
        }
        if (rect_contains(P.btn_search, x, y)) {
            char term[64] = { 0 };
            int g0 = s_app.exc_sel_start;
            int g1 = s_app.exc_sel_end;
            if (g1 > g0 + 6) g1 = g0 + 6;
            pp_typeset_extract_span_text(&s_app.cur_page, g0, g1, term, sizeof(term));
            open_chapter_search_with_term(term);
            return;
        }
        if (y >= P.exc_row1_y - 4 && y < P.exc_row2_y - 4) {
            static const int modes[5] = { -1, -2, 0, 2, 1 };
            int col = ((int)x - 20) * 5 / (cw - 40);
            if (col < 0) col = 0;
            if (col > 4) col = 4;
            if (pp_typeset_step_sentence(&s_app.cur_page, s_app.exc_sel_start, s_app.exc_sel_end,
                                         modes[col], &s_app.exc_sel_start, &s_app.exc_sel_end)) {
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
        } else if (y >= P.exc_row2_y - 4) {
            if (x < 20 + P.exc_left_w + 6) {
                open_reading_stats_view(PP_VIEW_READER, 1);
            } else {
                save_selected_sentence_excerpt();
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_READING_STATS) {
        const int top_h    = topbar_height((uint16_t)ch);
        const int tab_y    = top_h + 10;
        const int tab_h    = 56;
        const int footer_h = (ch < 800) ? 72 : 80;
        const int footer_y = ch - footer_h;

        if (y < top_h) {
            if (s_app.stats_return_view == PP_VIEW_READER && s_app.doc) {
                sync_page_excerpt_underlines();
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
            } else {
                scan_library_dir();
                s_app.view = PP_VIEW_LIBRARY;
            }
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        if (y >= tab_y && y < tab_y + tab_h + 4) {
            s_app.stats_tab = (x < cw / 2) ? 0 : 1;
            paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            return;
        }
        if (s_app.stats_tab == 0) {
            if (y >= footer_y && x >= cw - 304) {
                s_app.cfg.sleep_screen_style =
                    (s_app.cfg.sleep_screen_style == PP_SLEEP_READING_HEATMAP)
                        ? PP_SLEEP_RETAIN_PAGE
                        : PP_SLEEP_READING_HEATMAP;
                (void)pp_store_save_config(&s_app.cfg);
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            }
            return;
        }
        int per_page    = (ch < 800) ? 2 : 4;
        int total_pages = (s_app.excerpt_count + per_page - 1) / per_page;
        if (total_pages < 1) total_pages = 1;
        if (y >= footer_y) {
            if (x < cw / 3 && s_app.excerpt_page > 0) {
                s_app.excerpt_page--;
                s_app.excerpt_focus_idx = s_app.excerpt_page * per_page;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            } else if (x > (cw * 2) / 3 && s_app.excerpt_page + 1 < total_pages) {
                s_app.excerpt_page++;
                s_app.excerpt_focus_idx = s_app.excerpt_page * per_page;
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            }
            return;
        }
        int list_top = tab_y + tab_h + 12;
        if (s_app.excerpt_count > 0 && y >= list_top && y < footer_y) {
            int card_h = (footer_y - list_top - 10 * per_page) / per_page;
            int slot   = (y - list_top) / (card_h + 10);
            int idx    = s_app.excerpt_page * per_page + slot;
            int rel_y  = y - (list_top + slot * (card_h + 10));
            if (slot >= 0 && slot < per_page && idx >= 0 && idx < s_app.excerpt_count && rel_y >= 0 && rel_y < 54) {
                if (x >= cw - 222 && x < cw - 112) {
                    jump_to_saved_excerpt(&s_app.excerpt_list[idx]);
                } else if (x >= cw - 112) {
                    (void)pp_store_delete_excerpt(s_app.excerpt_list[idx].id);
                    invalidate_book_excerpt_cache();
                    s_app.excerpt_count = pp_store_load_excerpts(0, s_app.excerpt_list, PP_MAX_PAGE_EXCERPTS);
                    if (s_app.excerpt_focus_idx >= s_app.excerpt_count) {
                        s_app.excerpt_focus_idx = s_app.excerpt_count > 0 ? (s_app.excerpt_count - 1) : 0;
                    }
                    (void)pp_store_load_stats_overview(&s_app.pmu, &s_app.stats_ov);
                    sync_page_excerpt_underlines();
                    paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
                }
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_READER_MENU) {
        const bool has_undo = s_app.jump_undo.valid;
        reader_menu_layout_t M;
        compute_reader_menu_layout((uint16_t)cw, (uint16_t)ch, has_undo, &M);

        // 菜单展开态顶沿停靠进度条直点跳转（正文态不响应，防止误触）。
        // Interactive progress bar tap-to-seek docked above the open Reader Menu.
        if (y >= M.prog_bar.y - 4 && y < M.my) {
            int track_x = M.prog_bar.x + 8;
            int track_w = M.prog_bar.w - 16;
            if (track_w > 0 && s_app.doc) {
                int rel = (int)x - track_x;
                if (rel < 0) rel = 0;
                if (rel > track_w) rel = track_w;
                uint8_t pct = (uint8_t)((rel * 100 + track_w / 2) / track_w);
                if (pp_book_jump_percent(s_app.doc, pct, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                }
            }
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        if (y < M.prog_bar.y - 4) {
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
            return;
        }
        // 顶条快捷胶囊：[★ 收藏] 与 [深色]
        if (y >= M.my && y < M.my + M.header_h) {
            if (rect_contains(M.hdr_fav, x, y) && s_app.doc) {
                pp_reading_anchor_t cur_anc;
                pp_book_fill_anchor(s_app.doc, &cur_anc);
                if (cur_anc.book_crc32 != 0U) {
                    bool fav = pp_store_toggle_favorite(cur_anc.book_crc32);
                    show_toast(fav ? "★ 已收藏本书" : "已取消收藏本书", 1600ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                }
                return;
            }
            if (rect_contains(M.hdr_dark, x, y)) {
                s_app.cfg.dark_mode = !s_app.cfg.dark_mode;
                hal_display_set_dark_mode(s_app.cfg.dark_mode);
                (void)pp_store_save_config(&s_app.cfg);
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            return;
        }
        if (has_undo && y >= M.undo_y && y < M.undo_y + M.undo_h + 4) {
            if (pp_book_restore_jump(s_app.doc, &s_app.jump_undo, cw, ch, &s_app.cfg, &s_app.cur_page)) {
                s_app.jump_undo.valid = false;
                sync_page_excerpt_underlines();
                save_active_book_progress();
            }
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        if (y >= M.row_y[0] && y < M.row_y[0] + M.row_h) {
            int cur_ch = pp_book_current_chapter_index(s_app.doc);
            int n_ch   = pp_book_chapter_count(s_app.doc);
            bool acted = false;
            if (rect_contains(M.r1_prev_ch, x, y)) {
                if (cur_ch <= 0) {
                    show_toast("已经是第一章", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                    return;
                }
                if (pp_book_jump_chapter(s_app.doc, cur_ch - 1, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    save_active_book_progress();
                    acted = true;
                } else {
                    show_toast("已经是第一章", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                    return;
                }
            } else if (rect_contains(M.r1_minus5, x, y)) {
                pp_reading_anchor_t a0, a1;
                pp_jump_anchor_t try_undo = { 0 };
                pp_book_fill_anchor(s_app.doc, &a0);
                (void)pp_book_step_pages(s_app.doc, -5, cw, ch, &s_app.cfg, &try_undo, &s_app.cur_page);
                pp_book_fill_anchor(s_app.doc, &a1);
                if (!try_undo.valid && a0.spine_index == a1.spine_index &&
                    a0.block_index == a1.block_index && a0.byte_offset == a1.byte_offset) {
                    show_toast("已在全书首页", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                    return;
                }
                s_app.jump_undo = try_undo;
                save_active_book_progress();
                acted = true;
            } else if (rect_contains(M.r1_plus5, x, y)) {
                pp_reading_anchor_t a0, a1;
                pp_jump_anchor_t try_undo = { 0 };
                pp_book_fill_anchor(s_app.doc, &a0);
                (void)pp_book_step_pages(s_app.doc, 5, cw, ch, &s_app.cfg, &try_undo, &s_app.cur_page);
                pp_book_fill_anchor(s_app.doc, &a1);
                if (!try_undo.valid && a0.spine_index == a1.spine_index &&
                    a0.block_index == a1.block_index && a0.byte_offset == a1.byte_offset) {
                    show_toast("已在全书末页", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                    return;
                }
                s_app.jump_undo = try_undo;
                save_active_book_progress();
                acted = true;
            } else if (rect_contains(M.r1_next_ch, x, y)) {
                if (cur_ch + 1 >= n_ch ||
                    !pp_book_jump_chapter(s_app.doc, cur_ch + 1, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    show_toast("已经是最后一章", 1400ULL);
                    paint_current_view(EPD_REFRESH_FAST_DU, true);
                    return;
                }
                save_active_book_progress();
                acted = true;
            }
            if (acted) {
                sync_page_excerpt_underlines();
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
            return;
        }
        if (y >= M.row_y[1] && y < M.row_y[1] + M.row_h) {
            if (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ && rect_contains(M.r2_cbz, x, y)) {
                s_app.cfg.cbz_rtl_manga = !s_app.cfg.cbz_rtl_manga;
                (void)pp_store_save_config(&s_app.cfg);
                show_toast(s_app.cfg.cbz_rtl_manga ? "已切为日漫左翻 (RTL)" : "已切为常规右翻 (LTR)", 1600ULL);
                paint_current_view(EPD_REFRESH_FAST_DU, true);
            } else if (rect_contains(M.r2_minus, x, y) && s_app.cfg.style.font_size_px > PP_BODY_FONT_MIN_PX) {
                int nsz = (int)s_app.cfg.style.font_size_px - 2;
                if (nsz < PP_BODY_FONT_MIN_PX) nsz = PP_BODY_FONT_MIN_PX;
                s_app.cfg.style.font_size_px = (uint8_t)nsz;
                s_app.cfg.active_preset      = -1;
                (void)pp_store_save_config(&s_app.cfg);
                (void)pp_book_layout_current(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page);
                sync_page_excerpt_underlines();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (rect_contains(M.r2_plus, x, y) && s_app.cfg.style.font_size_px < PP_BODY_FONT_MAX_PX) {
                int nsz = (int)s_app.cfg.style.font_size_px + 2;
                if (nsz > PP_BODY_FONT_MAX_PX) nsz = PP_BODY_FONT_MAX_PX;
                s_app.cfg.style.font_size_px = (uint8_t)nsz;
                s_app.cfg.active_preset      = -1;
                (void)pp_store_save_config(&s_app.cfg);
                (void)pp_book_layout_current(s_app.doc, cw, ch, &s_app.cfg, &s_app.cur_page);
                sync_page_excerpt_underlines();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if (rect_contains(M.r2_ori, x, y)) {
                cycle_orientation_and_relayout();
            }
            return;
        }
        if (y >= M.row_y[2] && y < M.row_y[2] + M.row_h) {
            if (rect_contains(M.r3_search, x, y)) {
                run_chapter_search();
                s_app.view = PP_VIEW_CHAPTER_SEARCH;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            if (hal_storage_is_mounted()) {
                // 用户主动打开字体与版式面板时允许恢复扫描 /Fonts，即使此前曾由坏书触发过开机安全模式。
                // Allow scanning /Fonts when the user explicitly opens Font Settings, even after a Safe Mode boot.
                s_app.safe_mode_active = false;
                char fonts_dir[PP_MAX_PATH];
                snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
                pp_font_scan_directory(fonts_dir);
                s_app.fonts_scanned = true;
            }
            sync_selected_font_idx();
            s_app.pending_style  = s_app.cfg.style;
            s_app.font_focus_row = 0;
            s_app.view = PP_VIEW_FONT_SETTINGS;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        if (y >= M.row_y[3] && y < M.row_y[3] + M.row_h + 12) {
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
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else if (col == 3) {
                s_app.settings_return_view = PP_VIEW_READER;
                s_app.setting_page         = 0;
                s_app.setting_focus_idx    = 0;
                s_app.reset_prefs_armed    = false;
                s_app.view = PP_VIEW_SETTINGS;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            } else {
                close_active_book_clean();
                scan_library_dir();
                s_app.view = PP_VIEW_LIBRARY;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_FONT_SETTINGS) {
        const int top_h  = topbar_height((uint16_t)ch);
        const int prev_h = (ch < 800) ? 148 : 264;
        const int tab_y  = top_h + 10 + prev_h + 10;
        const int tab_h  = (ch < 800) ? 52 : 60;
        const int preset_h = (ch < 800) ? 70 : 80;
        const int preset_y = ch - preset_h;

        if (y < top_h) {
            if (x >= cw - 144 - 134 && x <= cw - 138) {
                pp_config_t def;
                pp_config_set_defaults(&def);
                s_app.pending_style               = def.style;
                s_app.cfg.active_preset           = def.active_preset;
                s_app.cfg.ui_follow_reader_font   = def.ui_follow_reader_font;
                s_app.cfg.epub_image_mode         = def.epub_image_mode;
                s_app.cfg.landscape_two_column    = def.landscape_two_column;
                s_app.selected_font_idx           = 0;
                pp_font_reset_to_builtin();
                pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);
                pp_font_clear_glyph_cache();
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            } else if (x < cw - 144 - 134) {
                apply_font_panel_and_return();
            }
            return;
        }
        if (y >= tab_y && y < tab_y + tab_h + 4) {
            s_app.font_panel_tab = (x < cw / 2) ? 0 : 1;
            s_app.font_focus_row = 0;
            paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            return;
        }
        if (y >= preset_y) {
            int pidx = ((int)x - 20) * 3 / (cw - 40);
            if (pidx >= 0 && pidx < 3) apply_preset_slot(pidx);
            return;
        }
        int rows_top = tab_y + tab_h + 6;
        if (y >= rows_top && y < preset_y) {
            int r = (y - rows_top) * 5 / (preset_y - rows_top);
            if (r >= 0 && r < 5) {
                int old_focus = (int)s_app.font_focus_row;
                s_app.font_focus_row = (uint8_t)r;
                cycle_font_panel_row(r, old_focus);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_TOC) {
        const int top_h    = topbar_height((uint16_t)ch);
        const int footer_h = (ch < 800) ? 72 : 84;
        const int footer_y = ch - footer_h;
        if (y < top_h) {
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(reader_restore_refresh_mode(), false);
            return;
        }
        if (y >= footer_y) {
            if (x < cw / 3) step_toc_page(-1);
            else if (x > (cw * 2) / 3) step_toc_page(1);
            return;
        }
        int per_page = (ch < 800) ? 4 : 8;
        if (y >= top_h && y < footer_y) {
            int r = (y - top_h) * per_page / (footer_y - top_h);
            int idx = (s_app.toc_focus_idx / per_page) * per_page + r;
            if (idx >= 0 && idx < pp_book_chapter_count(s_app.doc)) {
                if (pp_book_jump_chapter(s_app.doc, idx, cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                    sync_page_excerpt_underlines();
                    save_active_book_progress();
                }
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_CHAPTER_SEARCH) {
        chapter_search_layout_t L;
        compute_chapter_search_layout((uint16_t)cw, (uint16_t)ch, &L);
        if (y < L.top_h) {
            resume_reader_view_timing();
            s_app.view = PP_VIEW_READER;
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            return;
        }
        if (rect_contains(L.btn_bksp, x, y)) {
            size_t len = strlen(s_app.search_query);
            if (len > 0) {
                // 回退一个完整 UTF-8 码点 / Pop one complete UTF-8 codepoint
                while (len > 0 && ((uint8_t)s_app.search_query[len - 1] & 0xC0U) == 0x80U) len--;
                if (len > 0) len--;
                s_app.search_query[len] = '\0';
                run_chapter_search();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (rect_contains(L.btn_clear, x, y)) {
            s_app.search_query[0]  = '\0';
            s_app.search_hit_count = 0;
            s_app.search_hit_page  = 0;
            s_app.search_focus_idx = 0;
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        if (L.pager_h > 0 && y >= L.pager_y - 4 && y < L.kb_y) {
            int total_pg = (s_app.search_hit_count + L.per_page - 1) / L.per_page;
            if ((rect_contains(L.btn_prev_hits, x, y) || x < cw / 3) && s_app.search_hit_page > 0) {
                s_app.search_hit_page--;
                s_app.search_focus_idx = s_app.search_hit_page * L.per_page;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            } else if ((rect_contains(L.btn_next_hits, x, y) || x > (cw * 2) / 3) &&
                       s_app.search_hit_page + 1 < total_pg) {
                s_app.search_hit_page++;
                s_app.search_focus_idx = s_app.search_hit_page * L.per_page;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (s_app.search_hit_count > 0 && y >= L.list_y && y < L.list_y + L.list_h) {
            int row_h = L.list_h / L.per_page;
            if (row_h > 0) {
                int slot = (y - L.list_y) / row_h;
                int idx  = s_app.search_hit_page * L.per_page + slot;
                if (slot >= 0 && slot < L.per_page && idx >= 0 && idx < s_app.search_hit_count) {
                    const pp_search_hit_t *hit = &s_app.search_hits[idx];
                    if (pp_book_jump_to_anchor(s_app.doc, hit->spine_index, hit->block_index, hit->offset,
                                               cw, ch, &s_app.cfg, &s_app.jump_undo, &s_app.cur_page)) {
                        sync_page_excerpt_underlines();
                        save_active_book_progress();
                    }
                    resume_reader_view_timing();
                    s_app.view = PP_VIEW_READER;
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                }
            }
            return;
        }
        if (rect_contains(L.btn_space, x, y)) {
            size_t len = strlen(s_app.search_query);
            if (len + 1 < sizeof(s_app.search_query)) {
                s_app.search_query[len]     = ' ';
                s_app.search_query[len + 1] = '\0';
                run_chapter_search();
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (rect_contains(L.btn_prev, x, y)) {
            if (s_app.search_hit_page > 0) {
                s_app.search_hit_page--;
                s_app.search_focus_idx = s_app.search_hit_page * L.per_page;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (rect_contains(L.btn_next, x, y)) {
            int total_hit_pages = (s_app.search_hit_count + L.per_page - 1) / L.per_page;
            if (s_app.search_hit_page + 1 < total_hit_pages) {
                s_app.search_hit_page++;
                s_app.search_focus_idx = s_app.search_hit_page * L.per_page;
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
            return;
        }
        if (rect_contains(L.btn_go, x, y)) {
            run_chapter_search();
            paint_current_view(EPD_REFRESH_FAST_DU, false);
            return;
        }
        if (y >= L.kb_y) {
            int r = (y - L.kb_y) / (L.kb_row_h + 6);
            if (r >= 0 && r < 4) {
                const char *row_str = k_search_kb_rows[r];
                int n = (int)strlen(row_str);
                int gap = 5;
                int kw = (cw - 40 - gap * (n - 1)) / n;
                int total_w = kw * n + gap * (n - 1);
                int x0 = (cw - total_w) / 2;
                if (x >= x0 && x < x0 + total_w) {
                    int k = (x - x0) / (kw + gap);
                    if (k >= 0 && k < n) {
                        size_t len = strlen(s_app.search_query);
                        if (len + 1 < sizeof(s_app.search_query)) {
                            s_app.search_query[len]     = row_str[k];
                            s_app.search_query[len + 1] = '\0';
                            run_chapter_search();
                            paint_current_view(EPD_REFRESH_FAST_DU, false);
                        }
                    }
                }
            }
        }
        return;
    }

    if (s_app.view == PP_VIEW_SETTINGS) {
        settings_layout_t S;
        compute_settings_layout((uint16_t)cw, (uint16_t)ch, &S);

        if (y < S.top_h) {
            if (rect_contains(S.btn_page_tab, x, y) ||
                (x >= S.btn_page_tab.x - 4 && x < S.btn_page_tab.x + S.btn_page_tab.w + 4)) {
                s_app.setting_page      = (uint8_t)((s_app.setting_page + 1U) % 3U);
                s_app.setting_focus_idx = 0;
                s_app.reset_prefs_armed = false;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                return;
            }
            // 仅左侧返回标题区触发退出设置，右上角电量点击保持当前视图。
            // Only the left back-title region dismisses Settings; tapping the battery keeps this view open.
            if (x < S.btn_page_tab.x - 4) {
                exit_settings_to_return_view();
            }
            return;
        }
        if (y >= S.footer_y) {
            if (rect_contains(S.btn_credits, x, y) || x >= S.btn_credits.x - 16) {
                s_app.reset_prefs_armed = false;
                s_app.setting_focus_idx = 6;
                s_app.show_credits      = true;
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
            }
            return;
        }
        if (y >= S.top_h && y < S.footer_y) {
            int r = (y - S.top_h) / S.row_h;
            if (r < 0) r = 0;
            if (r > 5) r = 5;
            int old_focus = (int)s_app.setting_focus_idx;
            s_app.setting_focus_idx = (uint8_t)r;

            if (s_app.setting_page == 0 && r == 0) {
                s_app.reset_prefs_armed = false;
                if (rect_contains(S.row0_wifi, x, y)) {
                    start_wifi_transfer_view();
                } else if (rect_contains(S.row0_usb, x, y)) {
                    start_usb_msc_view();
                } else {
                    paint_settings_rows_partial(old_focus, r);
                }
                return;
            }
            if (s_app.setting_page == 0 && r == 5) {
                s_app.reset_prefs_armed = false;
                if (rect_contains(S.row5_guide, x, y)) {
                    s_app.show_onboarding = true;
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                } else if (rect_contains(S.row5_ota, x, y)) {
                    trigger_local_ota_from_settings();
                } else {
                    paint_settings_rows_partial(old_focus, r);
                }
                return;
            }
            cycle_setting_row_ex(r, old_focus);
        }
        return;
    }

    if (s_app.view == PP_VIEW_WIFI_TRANSFER) {
        if (y < topbar_height((uint16_t)ch) || y >= ch - 110) {
            stop_wifi_transfer_view();
        }
        return;
    }

    if (s_app.view == PP_VIEW_USB_MSC) {
        if (y < topbar_height((uint16_t)ch) || y >= ch / 2) {
            stop_usb_msc_view();
        }
        return;
    }

    if (s_app.view == PP_VIEW_IMAGE_LIGHTBOX) {
        if (y < topbar_height((uint16_t)ch)) {
            resume_reader_view_timing();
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
    if (opts) {
        s_app.vcom_mv          = opts->factory_vcom_mv;
        s_app.safe_mode_active = opts->safe_mode_recovery;
    }

    if (!pp_arenas_init(&s_app.arenas)) return false;
    pp_image_bind_arena(s_app.arenas.image_decode_pool, s_app.arenas.image_decode_cap);
    pp_book_bind_arenas(&s_app.arenas);

    if (!pp_encoding_init(hal_assets_root())) return false;
    if (!pp_font_init(&s_app.arenas)) return false;

    // 唤醒即时反馈：先从内置片上 LittleFS 读取方向与视觉配置；开屏动画开启时直接以单次上电播完 3 帧墨韵过渡
    // （不再叠加 1 秒的冷启 GC16 唤醒徽标），关闭动画或安全模式时回退单步唤醒徽标。
    // Instant wake feedback: play the single-power-cycle 3-frame ink reveal when boot_anim_enabled=true
    // (avoiding a redundant ~1s cold GC16 wake badge before it), or fall back to the wake badge when off/safe.
    hal_pmu_set_wake_led(true);
    pp_store_load_config(&s_app.cfg);
    hal_display_set_orientation(s_app.cfg.orientation);
    hal_display_set_dark_mode(s_app.cfg.dark_mode);
    hal_display_set_gray8_mode(s_app.cfg.gray8_fast_mode);
    if (s_app.cfg.boot_anim_enabled && !s_app.safe_mode_active) {
        play_boot_ink_transition();
    } else {
        paint_wake_hint_badge();
    }

    bool sd_ready = hal_storage_mount(hal_sdcard_root());
    if (sd_ready && !s_app.safe_mode_active) {
        pp_store_ensure_sd_dirs();
        pp_store_load_config(&s_app.cfg);
    }

    if (s_app.safe_mode_active) {
        // Crash Guard 触发：清空可能损坏的外置字库与词典加载，停留书架安全模式。
        // Crash Guard recovery: skip external fonts/dicts and land safely on Bookshelf.
        s_app.cfg.style.font_file[0]    = '\0';
        s_app.cfg.style.face_index      = 0;
        s_app.safe_mode_font_suppressed = true;
        pp_font_reset_to_builtin();
        strncpy(s_app.banner_msg,
                "上次打开的文件或字体异常已自动跳过，已恢复内置安全模式",
                sizeof(s_app.banner_msg) - 1);
    }

    hal_display_set_orientation(s_app.cfg.orientation);
    hal_display_set_dark_mode(s_app.cfg.dark_mode);
    hal_display_set_gray8_mode(s_app.cfg.gray8_fast_mode);
    hal_pmu_set_timezone(s_app.cfg.tz_offset_min);
    (void)hal_pmu_set_charge_led(s_app.cfg.charge_led_enabled);
    hal_wifi_portal_set_pin_required(s_app.cfg.wifi_pin_required);
    hal_sensor_set_auto_rotate(s_app.cfg.auto_rotate);
    pp_font_set_ui_follow(s_app.cfg.ui_follow_reader_font);

    if (sd_ready && !s_app.safe_mode_active) {
        hal_boot_set_opening_flag(true);
        char fonts_dir[PP_MAX_PATH];
        snprintf(fonts_dir, sizeof(fonts_dir), "%s/Fonts", hal_sdcard_root());
        // 冷启动仅直载当前配置的单个正文字体（及可选 fallback.ttf/.otf），跳过全目录 /Fonts 字体名扫描，
        // 推迟至首次打开阅读菜单或字体面板时再惰性扫描。
        // At cold boot load only the active configured body font (plus optional fallback.ttf/.otf);
        // defer full /sdcard/Fonts directory scanning until Reader Menu or Font Settings opens.
        if (!pp_font_select_body(fonts_dir, s_app.cfg.style.font_file, s_app.cfg.style.face_index)) {
            s_app.cfg.style.font_file[0] = '\0';
            s_app.cfg.style.face_index   = 0;
            pp_font_reset_to_builtin();
            strncpy(s_app.banner_msg,
                    "外置字体加载失败，已自动回退内置字体",
                    sizeof(s_app.banner_msg) - 1);
        }
    }
    // 冷启动仅挂载 4KB 内置词典，外置 /sdcard/Dicts 的 StarDict 稀疏索引推迟至首次长按查词时按需构建。
    // Mount only the 4KB built-in dictionary at boot; defer external /sdcard/Dicts indexing until first lookup.
    (void)pp_dict_init(hal_assets_root(), NULL);

    refresh_pmu_snapshot();
    s_app.last_activity_ms = hal_uptime_ms();

    // 二级低电检查：若开机 PMU 有效且未充电 <= 3%（含 0%），直接展示安全提示并断电护池。
    // Boot low-battery cutoff: power off safely whenever valid PMU reports <=3% (incl. 0%) unplugged.
    if (s_app.pmu_valid && !s_app.pmu.is_charging && s_app.pmu.battery_percent <= 3U) {
        hal_boot_set_opening_flag(false);
        hal_pmu_set_wake_led(false);
        trigger_critical_low_battery_cutoff();
        return true;
    }

    // 正常冷启动快通路径：若存在上次阅读会话则跳过全量书架扫描，先刷出正文首屏再落盘新会话记录！
    // Fast-path cold resume: skip full bookshelf scan, paint the page first, then persist the new session!
    if (!s_app.safe_mode_active) {
        s_app.has_resume_card = pp_store_load_last_session(&s_app.resume_anchor);
        if (s_app.has_resume_card && open_book_at_path_ex(s_app.resume_anchor.book_path, true, true)) {
            paint_current_view(EPD_REFRESH_FULL_GC16, false);
            hal_pmu_set_wake_led(false);
            save_active_book_progress_ex(true);
            return true;
        }
    }

    scan_library_dir();

    if (!s_app.safe_mode_active) {
        if (!s_app.cfg.first_boot_done && s_app.lib_count == 1 &&
            strstr(s_app.lib_items[0].full_path, "welcome_guide.epub") != NULL) {
            if (open_book_at_path_ex(s_app.lib_items[0].full_path, false, true)) {
                paint_current_view(EPD_REFRESH_FULL_GC16, false);
                hal_pmu_set_wake_led(false);
                save_active_book_progress_ex(true);
                return true;
            }
        }
    }

    s_app.view = PP_VIEW_LIBRARY;
    paint_current_view(EPD_REFRESH_FULL_GC16, false);
    hal_pmu_set_wake_led(false);
    hal_boot_set_opening_flag(false);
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

    // 周期巡检 PMU 3% 临界低电断电保护与无线传书 5 分钟超时看门狗：
    // 空闲定周期事件强制刷新 PMU 以实时捕获低电；活跃按键/触控事件按 15s 节流避免 I2C 阻塞翻页。
    // Force PMU poll on idle ticks for 3% battery cutoff; throttle during active user input to keep flips snappy.
    const bool is_idle_tick = (!evt || evt->type == INPUT_EVT_NONE);

    // 自动消散顶部免打扰微提示：始终清除过期文案，但仅在空闲滴答时触发独立重绘，
    // 严格遵守单事件单帧合并提交（Coalesced Paint）契约。
    // Clear expired toast unconditionally, but trigger a standalone repaint only on idle ticks
    // to preserve the single-commit Coalesced Paint contract for active input events.
    if (s_app.toast_msg[0] && now >= s_app.toast_expire_ms) {
        s_app.toast_msg[0] = '\0';
        bool disarmed_reset = s_app.reset_prefs_armed;
        s_app.reset_prefs_armed = false;
        if (is_idle_tick) {
            if (s_app.view == PP_VIEW_SETTINGS) {
                paint_settings_rows_partial(6, (disarmed_reset && s_app.setting_page == 2) ? 5 : -1);
            } else if (s_app.view == PP_VIEW_FONT_SETTINGS) {
                paint_current_view(EPD_REFRESH_PARTIAL_GC16, false);
            } else if (s_app.view == PP_VIEW_READER) {
                paint_current_view(reader_restore_refresh_mode(), false);
            } else if (s_app.view == PP_VIEW_READER_MENU ||
                       s_app.view == PP_VIEW_LIBRARY || s_app.view == PP_VIEW_READING_STATS ||
                       s_app.view == PP_VIEW_FOOTNOTE_POPOVER || s_app.view == PP_VIEW_DICT_POPOVER ||
                       s_app.view == PP_VIEW_EXCERPT_POPOVER || s_app.view == PP_VIEW_BOOK_FINISHED_POPOVER) {
                paint_current_view(EPD_REFRESH_FAST_DU, false);
            }
        }
    }

    refresh_pmu_snapshot_ex(is_idle_tick);
    if (s_app.pmu_valid && !s_app.pmu.is_charging && s_app.pmu.battery_percent <= 3U &&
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

    if (is_idle_tick) {
        // 可选加速度计自动旋转（1.5 秒稳定防抖；默认关闭零耗电，仅在阅读/书架活跃态检测）。
        // Optional accelerometer auto-rotation (1.5s stability debounce; off by default for 0 uA).
        if (s_app.cfg.auto_rotate &&
            (s_app.view == PP_VIEW_READER || s_app.view == PP_VIEW_LIBRARY) &&
            !s_app.show_onboarding &&
            (s_app.last_auto_rot_poll_ms == 0 || now >= s_app.last_auto_rot_poll_ms + 250ULL)) {
            s_app.last_auto_rot_poll_ms = now;
            epd_orientation_t cand = s_app.cfg.orientation;
            if (hal_sensor_poll_orientation(&cand) && cand != s_app.cfg.orientation) {
                if (!s_app.auto_rot_pending || cand != s_app.auto_rot_cand) {
                    s_app.auto_rot_cand     = cand;
                    s_app.auto_rot_since_ms = now;
                    s_app.auto_rot_pending  = true;
                } else if (now >= s_app.auto_rot_since_ms && (now - s_app.auto_rot_since_ms) >= 1500ULL) {
                    s_app.auto_rot_pending = false;
                    s_app.cfg.orientation  = cand;
                    hal_display_set_orientation(cand);
                    (void)pp_store_save_config(&s_app.cfg);
                    if (s_app.doc) {
                        (void)pp_book_layout_current(s_app.doc, hal_display_width(), hal_display_height(),
                                                     &s_app.cfg, &s_app.cur_page);
                        sync_page_excerpt_underlines();
                    }
                    paint_current_view(EPD_REFRESH_FULL_GC16, false);
                }
            } else {
                s_app.auto_rot_pending = false;
            }
        }

        // 空闲 3 秒后将防抖延迟的翻页进度合并落盘，并趁空闲预排下一页与预热字形。
        // Flush debounced page-turn progress after 3s idle and warm next-page layout/glyphs.
        if (s_app.doc && s_app.progress_dirty &&
            now >= s_app.progress_dirty_since_ms &&
            (now - s_app.progress_dirty_since_ms) >= 3000ULL) {
            save_active_book_progress();
        }
        if (s_app.doc && s_app.prefetch_pending &&
            s_app.view == PP_VIEW_READER && !s_app.show_onboarding) {
            (void)pp_book_prefetch_next(s_app.doc, hal_display_width(), hal_display_height(), &s_app.cfg);
            s_app.prefetch_pending = false;
        }

        // 无操作超时自动进入休眠（无线传书与 USB U 盘期间不休眠）
        if (s_app.cfg.sleep_timeout_min > 0 &&
            s_app.view != PP_VIEW_SLEEP &&
            s_app.view != PP_VIEW_WIFI_TRANSFER &&
            s_app.view != PP_VIEW_USB_MSC &&
            s_app.view != PP_VIEW_LOW_BATTERY_CUTOFF) {
            uint64_t limit_ms = (uint64_t)s_app.cfg.sleep_timeout_min * 60000ULL;
            if (now >= s_app.last_activity_ms && (now - s_app.last_activity_ms) >= limit_ms) {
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
            handle_key_event(evt->key_id, true);
            break;

        case INPUT_EVT_TOUCH_TAP:
            handle_touch_tap(evt->x, evt->y);
            break;

        case INPUT_EVT_TOUCH_LONG:
            // 正文长按 >= 420 ms：100% 确定性打开「离线查词 / 摘录此句」双签浮层（杜绝随机跳页冲突）。
            // 书架书目行长按 >= 420 ms：一键切换收藏（★）。
            // Long-press in Reader opens [Dict | Excerpt]; long-press on a Library book row toggles favorite.
            if (s_app.view == PP_VIEW_READER && !s_app.show_onboarding) {
                int gidx = pp_typeset_hit_glyph(&s_app.cur_page, evt->x, evt->y);
                if (gidx >= 0) {
                    s_app.dict_open_x       = evt->x;
                    s_app.dict_open_y       = evt->y;
                    s_app.dict_open_has_pos = true;
                    open_dict_popover_at_glyph(gidx);
                } else {
                    // 无文字区长按图片（含 CBZ 漫画页）可进入横屏看图灯箱放大。
                    // Long-pressing an image (including a CBZ page) opens Image Lightbox.
                    for (uint8_t i = 0; i < s_app.cur_page.image_count; ++i) {
                        const pp_placed_image_t *im = &s_app.cur_page.images[i];
                        pp_rect_t ir = { im->x, im->y, (int16_t)im->w, (int16_t)im->h };
                        if (rect_contains(ir, evt->x, evt->y)) {
                            pause_reader_view_timing();
                            s_app.lightbox_zip_idx = im->zip_entry_idx;
                            strncpy(s_app.lightbox_caption, im->caption, sizeof(s_app.lightbox_caption) - 1);
                            s_app.lightbox_zoom_2x = false;
                            s_app.view = PP_VIEW_IMAGE_LIGHTBOX;
                            paint_current_view(EPD_REFRESH_FULL_GC16, false);
                            break;
                        }
                    }
                }
            } else if (s_app.view == PP_VIEW_FONT_SETTINGS) {
                const int ch_h = hal_display_height();
                const int cw_w = hal_display_width();
                const int preset_h = (ch_h < 800) ? 70 : 80;
                const int preset_y = ch_h - preset_h;
                if (evt->y >= preset_y) {
                    int pidx = ((int)evt->x - 20) * 3 / (cw_w - 40);
                    if (pidx >= 0 && pidx < PP_PRESET_COUNT) {
                        save_current_to_preset_slot(pidx);
                    }
                }
            } else if (s_app.view == PP_VIEW_LIBRARY && !s_app.show_onboarding) {
                lib_layout_t L;
                compute_library_layout(hal_display_width(), hal_display_height(), &L);
                if (L.row_h > 0 && evt->y >= L.list_y && evt->y < L.footer_y) {
                    int r = (evt->y - L.list_y) / L.row_h;
                    int idx = s_app.lib_page * L.per_page + r;
                    if (r >= 0 && r < L.per_page && idx >= 0 && idx < s_app.lib_view_count) {
                        toggle_library_row_favorite(idx);
                    }
                }
            }
            break;

        case INPUT_EVT_TOUCH_SWIPE_L:
        case INPUT_EVT_TOUCH_SWIPE_R: {
            int dir = (evt->type == INPUT_EVT_TOUCH_SWIPE_L) ? 1 : -1;
            if (s_app.view == PP_VIEW_BOOK_FINISHED_POPOVER && dir < 0) {
                resume_reader_view_timing();
                s_app.view = PP_VIEW_READER;
                paint_current_view(reader_restore_refresh_mode(), false);
            } else if (s_app.view == PP_VIEW_READER && !s_app.show_onboarding) {
                if (s_app.cfg.orientation == EPD_ORIENT_180_PORTRAIT_L) dir = -dir;
                if (s_app.doc && pp_book_format(s_app.doc) == PP_FMT_CBZ && s_app.cfg.cbz_rtl_manga) {
                    dir = -dir;
                }
                perform_reader_page_turn(dir);
            } else if (s_app.view == PP_VIEW_LIBRARY) {
                step_library_page(dir);
            } else if (s_app.view == PP_VIEW_TOC) {
                step_toc_page(dir);
            }
            break;
        }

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
        uint32_t wait_ms = (s_app.view == PP_VIEW_WIFI_TRANSFER || s_app.toast_msg[0])
            ? 500U
            : ((s_app.cfg.auto_rotate && (s_app.view == PP_VIEW_READER || s_app.view == PP_VIEW_LIBRARY))
                   ? 300U
                   : ((s_app.progress_dirty || s_app.prefetch_pending) ? 1000U : 2000U));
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
        flush_pending_progress_if_dirty();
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
