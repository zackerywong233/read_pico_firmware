/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：本地目录初始化、双备份进度落盘、config.json 序列化、三款中式线装书封生成，
 *       以及跨固件开放规范 ORD-1 (/ReadingData/) 阅读进度、时长统计、26 周热力图与句子摘录实现。
 *
 * English: Implementation of SD directory bootstrap, dual-backup session persistence,
 * config.json serialization, 3-style Chinese thread-bound cover synthesis, and
 * OpenInk Reading Data v1.0 (ORD-1) progress, duration stats, 26-week heatmap, and excerpts.
 *
 * 冻结：所有重要落盘采用写临时文件再 rename 原子替换或 LittleFS COW，防止掉电半截损坏。
 * Frozen: Write temp files + atomic rename alongside LittleFS COW to prevent partial-write corruption.
 */

#include "pp_store.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "pp_font.h"

#define PP_SESSION_MAGIC 0x50505331U
#define MAX_DAILY_ROWS   400

typedef struct {
    char     date[12]; // YYYY-MM-DD
    uint32_t read_sec;
    uint32_t pages_turned;
    uint32_t excerpts_added;
    uint32_t books_touched;
} daily_row_t;

typedef struct {
    char     book_id[12];
    char     format[12];
    uint32_t file_size;
    uint8_t  progress_pct;
    char     status[12];
    uint32_t total_read_sec;
    uint32_t read_sessions;
    uint32_t spine_idx;
    uint16_t block_idx;
    uint32_t byte_offset;
    char     updated_at[20];
    char     rel_path[PP_MAX_PATH];
    char     title[PP_MAX_NAME];
    char     chapter[PP_MAX_NAME];
} ord_prog_row_t;

static uint32_t s_last_day_book_crc = 0;
static char     s_last_day_str[12]  = { 0 };
static bool     s_sd_dirs_ready     = false;
static char     s_sd_dirs_root[PP_MAX_PATH] = { 0 };

static void make_dir_if_missing(const char *path) {
    if (!path || !path[0]) return;
    (void)mkdir(path, 0777);
}

static const char *active_data_root(char *out_dir, size_t cap) {
    if (hal_storage_is_mounted()) {
        snprintf(out_dir, cap, "%s/ReadingData", hal_sdcard_root());
    } else {
        s_sd_dirs_ready = false;
        make_dir_if_missing(hal_state_root());
        snprintf(out_dir, cap, "%s/ReadingData", hal_state_root());
    }
    make_dir_if_missing(out_dir);
    return out_dir;
}

static void write_ord1_spec_readme_if_missing(const char *rd_dir) {
    char p[PP_MAX_PATH];
    snprintf(p, sizeof(p), "%s/SPEC_V1.txt", rd_dir);
    FILE *chk = fopen(p, "rb");
    if (chk) {
        fclose(chk);
        return;
    }
    FILE *fw = fopen(p, "wb");
    if (!fw) return;
    fprintf(fw,
        "ORD-1: Open E-Ink Reading Data Specification v1.0\n"
        "Encoding: UTF-8 (LF)\n"
        "Files:\n"
        "  progress.tsv    -> book_id\\tformat\\tfile_size\\tprogress_pct\\tstatus\\ttotal_read_sec\\t"
        "read_sessions\\tspine_idx\\tblock_idx\\tbyte_offset\\tupdated_at\\trel_path\\ttitle\\tchapter\n"
        "  daily_stats.tsv -> date(YYYY-MM-DD)\\tread_sec\\tpages_turned\\texcerpts_added\\tbooks_touched\n"
        "  excerpts.jsonl  -> {\"v\":1,\"id\":...,\"book_id\":...,\"title\":...,\"chapter\":...,\"pct\":...,"
        "\"spine\":...,\"block\":...,\"offset\":...,\"len\":...,\"created_at\":...,\"text\":...,\"note\":...}\n"
        "Book Fingerprint (book_id): IEEE 802.3 CRC32 hex over (uint32_le(file_size) + head_2048B + tail_2048B).\n"
    );
    fclose(fw);
}

void pp_store_ensure_sd_dirs(void) {
    if (!hal_storage_is_mounted()) {
        s_sd_dirs_ready = false;
        return;
    }
    const char *sd = hal_sdcard_root();
    if (!sd || !sd[0]) return;
    if (s_sd_dirs_ready && strcmp(s_sd_dirs_root, sd) == 0) {
        struct stat st_chk;
        char chk_p[PP_MAX_PATH];
        snprintf(chk_p, sizeof(chk_p), "%s/.picopure/cache", sd);
        if (stat(chk_p, &st_chk) == 0) {
            return;
        }
        s_sd_dirs_ready = false;
    }
    char p[PP_MAX_PATH];

    const char *dirs[] = {
        "Books", "Fonts", "Dicts", "Lockscreen", "wallpapers", "ReadingData",
        ".picopure", ".picopure/covers", ".picopure/progress", ".picopure/cache"
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        snprintf(p, sizeof(p), "%s/%s", sd, dirs[i]);
        make_dir_if_missing(p);
    }
    snprintf(p, sizeof(p), "%s/ReadingData", sd);
    write_ord1_spec_readme_if_missing(p);
    snprintf(s_sd_dirs_root, sizeof(s_sd_dirs_root), "%s", sd);
    s_sd_dirs_ready = true;
}

static uint32_t crc32_step(uint32_t crc, const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return crc;
}

uint32_t pp_store_book_crc32(const char *book_path) {
    if (!book_path || !book_path[0]) return 0;
    FILE *f = fopen(book_path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return 0; }

    uint32_t crc = 0xFFFFFFFFU;
    uint32_t sz_u32 = (uint32_t)sz;
    uint8_t sz_le[4] = {
        (uint8_t)(sz_u32 & 0xFFU),
        (uint8_t)((sz_u32 >> 8) & 0xFFU),
        (uint8_t)((sz_u32 >> 16) & 0xFFU),
        (uint8_t)((sz_u32 >> 24) & 0xFFU),
    };
    crc = crc32_step(crc, sz_le, 4);

    const size_t window_bytes = 2048U;
    uint8_t chunk[512];
    if (fseek(f, 0, SEEK_SET) == 0) {
        size_t rem = (sz < (long)window_bytes) ? (size_t)sz : window_bytes;
        while (rem > 0) {
            size_t want = rem < sizeof(chunk) ? rem : sizeof(chunk);
            size_t n = fread(chunk, 1, want, f);
            if (n == 0) break;
            crc = crc32_step(crc, chunk, n);
            rem -= n;
        }
    }
    if (sz > (long)window_bytes) {
        if (fseek(f, sz - (long)window_bytes, SEEK_SET) == 0) {
            size_t rem = window_bytes;
            while (rem > 0) {
                size_t want = rem < sizeof(chunk) ? rem : sizeof(chunk);
                size_t n = fread(chunk, 1, want, f);
                if (n == 0) break;
                crc = crc32_step(crc, chunk, n);
                rem -= n;
            }
        }
    }
    fclose(f);
    return ~crc;
}

/* ---- 日期与字符串清洗辅助 / Civil Date & Sanitizer Helpers ---- */

// Hinnant 公历转连续天数算法（用于精确计算 26 周热力图与连续打卡天数）
// Hinnant civil-to-days algorithm for exact streak and 182-day heatmap indexing.
static int32_t days_from_civil(int y, int m, int d) {
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + (int32_t)doe - 719468;
}

static int32_t parse_ymd_to_days(const char *ymd) {
    int y = 0, m = 0, d = 0;
    if (!ymd || sscanf(ymd, "%d-%d-%d", &y, &m, &d) != 3) return -1;
    if (y < 2000 || m < 1 || m > 12 || d < 1 || d > 31) return -1;
    return days_from_civil(y, m, d);
}

static void format_pmu_date(const hal_pmu_status_t *pmu_opt, char out_ymd[12], char out_iso[20]) {
    hal_pmu_status_t local_pmu;
    if (!pmu_opt) {
        if (hal_pmu_get_status(&local_pmu)) pmu_opt = &local_pmu;
    }
    int y = (pmu_opt && pmu_opt->year >= 2024) ? pmu_opt->year : 2026;
    int m = (pmu_opt && pmu_opt->month >= 1 && pmu_opt->month <= 12) ? pmu_opt->month : 1;
    int d = (pmu_opt && pmu_opt->day >= 1 && pmu_opt->day <= 31) ? pmu_opt->day : 1;
    int hh = (pmu_opt && pmu_opt->hour <= 23) ? pmu_opt->hour : 0;
    int mm = (pmu_opt && pmu_opt->minute <= 59) ? pmu_opt->minute : 0;
    if (out_ymd) snprintf(out_ymd, 12, "%04d-%02d-%02d", y, m, d);
    if (out_iso) snprintf(out_iso, 20, "%04d-%02d-%02dT%02d:%02d", y, m, d, hh, mm);
}

static void sanitize_tsv_cell(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 1 < cap; ++i) {
        char c = src[i];
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        dst[o++] = c;
    }
    dst[o] = '\0';
}

static void to_sd_rel_path(const char *full_path, char *out_rel, size_t cap) {
    if (!full_path || !full_path[0]) {
        out_rel[0] = '\0';
        return;
    }
    const char *sd = hal_sdcard_root();
    size_t sd_len = sd ? strlen(sd) : 0;
    if (sd_len > 0 && strncmp(full_path, sd, sd_len) == 0 &&
        (full_path[sd_len] == '/' || full_path[sd_len] == '\0')) {
        const char *p = full_path + sd_len;
        while (*p == '/') p++;
        sanitize_tsv_cell(p, out_rel, cap);
        return;
    }
    // 非 SD 卡路径（如只读内置 /assets/welcome_guide.epub）保留完整路径，避免回拼成 /sdcard/assets/...
    // Preserve non-SD absolute paths (e.g. /assets/welcome_guide.epub) so restore never prepends /sdcard.
    sanitize_tsv_cell(full_path, out_rel, cap);
}

static uint32_t probe_file_size_u32(const char *path) {
    if (!path || !path[0]) return 0;
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 0) return (uint32_t)st.st_size;
    return 0;
}

static const char *infer_format_code(const char *path, const char *fallback) {
    if (fallback && fallback[0]) return fallback;
    if (!path) return "TXT";
    size_t n = strlen(path);
    if (n > 8 && strcasecmp(path + n - 8, ".fb2.zip") == 0) return "FB2";
    const char *ext = strrchr(path, '.');
    if (!ext) return "TXT";
    if (strcasecmp(ext, ".epub") == 0) return "EPUB";
    if (strcasecmp(ext, ".md") == 0 || strcasecmp(ext, ".markdown") == 0) return "MD";
    if (strcasecmp(ext, ".mobi") == 0 || strcasecmp(ext, ".azw") == 0 || strcasecmp(ext, ".prc") == 0) return "MOBI";
    if (strcasecmp(ext, ".fb2") == 0 || strcasecmp(ext, ".fbz") == 0) return "FB2";
    if (strcasecmp(ext, ".cbz") == 0) return "CBZ";
    if (strcasecmp(ext, ".html") == 0 || strcasecmp(ext, ".htm") == 0 || strcasecmp(ext, ".xhtml") == 0) return "HTML";
    if (strcasecmp(ext, ".rtf") == 0) return "RTF";
    return "TXT";
}

/* ---- 极简零依赖 config.json 读写 / Lightweight config.json Serializer & Parser ---- */

// 词法级 JSON 键定位器：逐 token 跳过字符串值与转义符，仅匹配对象键且后紧跟 ':' 的值起点。
// Lexical JSON key finder: skips string literals/escapes so values never masquerade as keys.
static const char *find_json_key_val(const char *json, const char *key) {
    if (!json || !key || !key[0]) return NULL;
    size_t klen = strlen(key);
    const char *p = json;
    while (*p) {
        if (*p == '"') {
            const char *s0 = p + 1;
            const char *q = s0;
            while (*q && *q != '"') {
                if (*q == '\\' && q[1]) q += 2;
                else q++;
            }
            if (*q != '"') return NULL;
            size_t slen = (size_t)(q - s0);
            const char *after = q + 1;
            while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') after++;
            if (*after == ':') {
                if (slen == klen && memcmp(s0, key, klen) == 0) {
                    after++;
                    while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') after++;
                    return after;
                }
            }
            p = q + 1;
            continue;
        }
        p++;
    }
    return NULL;
}

static int store_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool find_json_int(const char *json, const char *key, int *out_val) {
    const char *p = find_json_key_val(json, key);
    if (!p) return false;
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        *out_val = (int)strtol(p, NULL, 10);
        return true;
    }
    return false;
}

static void find_json_bool(const char *json, const char *key, bool *out_val) {
    const char *p = find_json_key_val(json, key);
    if (!p) return;
    if (strncmp(p, "true", 4) == 0) *out_val = true;
    else if (strncmp(p, "false", 5) == 0) *out_val = false;
}

static void json_escape_str(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    size_t o = 0;
    if (src) {
        for (size_t i = 0; src[i] && o + 2 < cap; ++i) {
            unsigned char c = (unsigned char)src[i];
            if (c == '"' || c == '\\') {
                dst[o++] = '\\';
                dst[o++] = (char)c;
            } else if (c == '\n') {
                dst[o++] = '\\';
                dst[o++] = 'n';
            } else if (c == '\r') {
                dst[o++] = '\\';
                dst[o++] = 'r';
            } else if (c == '\t') {
                dst[o++] = '\\';
                dst[o++] = 't';
            } else if (c < 0x20U) {
                // 转义所有 < 0x20 控制字符，确保输出严格合法的 JSON 字符串。
                // Escape all <0x20 control bytes to keep JSON output strictly RFC 8259 compliant.
                if (o + 6 < cap) {
                    static const char k_hex[] = "0123456789abcdef";
                    dst[o++] = '\\';
                    dst[o++] = 'u';
                    dst[o++] = '0';
                    dst[o++] = '0';
                    dst[o++] = k_hex[(c >> 4) & 0x0FU];
                    dst[o++] = k_hex[c & 0x0FU];
                } else {
                    break;
                }
            } else {
                dst[o++] = (char)c;
            }
        }
    }
    dst[o] = '\0';
}

// 统一原子写收尾：校验写入/ferror/fflush/fclose 后优先直接 rename（LittleFS/POSIX 真原子替换），
// 仅在 FATFS 等不允许直接覆盖 rename 失败时再 remove(dst) + rename，失败仅删 .tmp 保护旧文件。
// Atomic commit: prefer direct rename() first (atomic on LittleFS/POSIX), falling back to remove+rename for FATFS.
static bool finish_atomic_file(FILE *f, const char *tmp_path, const char *dst_path, bool ok) {
    if (ferror(f)) ok = false;
    if (fflush(f) != 0) ok = false;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        (void)remove(tmp_path);
        return false;
    }
    if (rename(tmp_path, dst_path) == 0) return true;
    (void)remove(dst_path);
    return rename(tmp_path, dst_path) == 0;
}

// 打开持久化文件；若主文件在断电窗口缺失而 .tmp 幸存，自动恢复改名回位。
// Open persistent file; if primary is absent after power loss while .tmp survived, recover automatically.
static FILE *fopen_or_recover_tmp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) return f;
    char tmp[PP_MAX_PATH + 8];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return NULL;
    f = fopen(tmp, "rb");
    if (!f) return NULL;
    fclose(f);
    if (rename(tmp, path) == 0) {
        return fopen(path, "rb");
    }
    return fopen(tmp, "rb");
}

static void find_json_str(const char *json, const char *key, char *out, size_t cap) {
    if (!json || !key || !out || cap == 0) return;
    const char *p = find_json_key_val(json, key);
    if (!p || *p != '"') return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n')      { out[i++] = '\n'; p++; continue; }
            if (*p == 'r')      { out[i++] = '\r'; p++; continue; }
            if (*p == 't')      { out[i++] = '\t'; p++; continue; }
            if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
                int h0 = store_hex_nibble(p[1]), h1 = store_hex_nibble(p[2]),
                    h2 = store_hex_nibble(p[3]), h3 = store_hex_nibble(p[4]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    if (cp < 0x80U) {
                        out[i++] = (char)cp;
                    } else if (cp < 0x800U && i + 2 < cap) {
                        out[i++] = (char)(0xC0U | (cp >> 6));
                        out[i++] = (char)(0x80U | (cp & 0x3FU));
                    } else if (i + 3 < cap) {
                        out[i++] = (char)(0xE0U | (cp >> 12));
                        out[i++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
                        out[i++] = (char)(0x80U | (cp & 0x3FU));
                    }
                    p += 5;
                    continue;
                }
            }
        }
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static bool read_config_file(const char *path, pp_config_t *cfg) {
    FILE *f = fopen_or_recover_tmp(path);
    if (!f) return false;
    const size_t buf_cap = 3072U;
    char *buf = (char *)hal_psram_alloc(buf_cap);
    if (!buf) { fclose(f); return false; }
    size_t n = fread(buf, 1, buf_cap - 1U, f);
    fclose(f);
    if (n < 16) { hal_psram_free(buf); return false; }
    buf[n] = '\0';

    int v = 0;
    find_json_bool(buf, "first_boot_done", &cfg->first_boot_done);
    if (find_json_int(buf, "orientation_deg", &v)) {
        cfg->orientation = (v == 90) ? EPD_ORIENT_90_LANDSCAPE_R
                         : (v == 180) ? EPD_ORIENT_180_PORTRAIT_L
                         : (v == 270) ? EPD_ORIENT_270_LANDSCAPE_L : EPD_ORIENT_0_PORTRAIT;
    }
    find_json_bool(buf, "landscape_two_column", &cfg->landscape_two_column);
    find_json_bool(buf, "ui_follow_reader_font", &cfg->ui_follow_reader_font);
    v = cfg->epub_image_mode;    find_json_int(buf, "epub_image_mode", &v);    cfg->epub_image_mode = (uint8_t)((v >= 0 ? v : 0) % 3);
    v = cfg->gc16_every_n_pages; find_json_int(buf, "gc16_every_n_pages", &v); cfg->gc16_every_n_pages = (uint8_t)v;
    v = cfg->sleep_timeout_min;  find_json_int(buf, "sleep_timeout_min", &v);  cfg->sleep_timeout_min = (uint8_t)v;
    v = cfg->sleep_screen_style; find_json_int(buf, "sleep_screen_style", &v); cfg->sleep_screen_style = (uint8_t)((v >= 0 ? v : 0) % PP_SLEEP_STYLE_COUNT);
    v = cfg->sleep_power_mode;   find_json_int(buf, "sleep_power_mode", &v);   cfg->sleep_power_mode = (uint8_t)((v >= 0 ? v : 0) % PP_SLEEP_POWER_MODE_COUNT);
    find_json_bool(buf, "boot_anim_enabled", &cfg->boot_anim_enabled);
    find_json_bool(buf, "dark_mode", &cfg->dark_mode);
    find_json_bool(buf, "gray8_fast_mode", &cfg->gray8_fast_mode);
    find_json_bool(buf, "power_key_page_turn", &cfg->power_key_page_turn);
    find_json_bool(buf, "cbz_rtl_manga", &cfg->cbz_rtl_manga);
    find_json_bool(buf, "charge_led_enabled", &cfg->charge_led_enabled);
    find_json_bool(buf, "wifi_pin_required", &cfg->wifi_pin_required);
    find_json_bool(buf, "auto_rotate", &cfg->auto_rotate);
    v = cfg->tz_offset_min;      find_json_int(buf, "tz_offset_min", &v);
    if (v >= -720 && v <= 840) cfg->tz_offset_min = (int16_t)v;
    v = cfg->lib_sort_mode;      find_json_int(buf, "lib_sort_mode", &v);      cfg->lib_sort_mode = (uint8_t)((v >= 0 ? v : 0) % PP_LIB_SORT_COUNT);
    v = cfg->wallpaper_index;    find_json_int(buf, "wallpaper_index", &v);    cfg->wallpaper_index = (uint16_t)(v >= 0 ? v : 0);
    v = cfg->cjk_enhance_mode;   find_json_int(buf, "cjk_enhance_mode", &v);   cfg->cjk_enhance_mode = (uint8_t)((v >= 0 ? v : 0) % 3);
    v = cfg->active_preset;      find_json_int(buf, "active_preset", &v);
    if (v < -1 || v >= PP_PRESET_COUNT) v = -1;
    cfg->active_preset = (int8_t)v;

    find_json_str(buf, "font_file", cfg->style.font_file, sizeof(cfg->style.font_file));
    v = cfg->style.face_index;        find_json_int(buf, "face_index", &v);        cfg->style.face_index = (uint8_t)v;
    v = cfg->style.font_size_px;      find_json_int(buf, "font_size_px", &v);      if (v >= PP_BODY_FONT_MIN_PX && v <= PP_BODY_FONT_MAX_PX) cfg->style.font_size_px = (uint8_t)v;
    v = cfg->style.weight_level;      find_json_int(buf, "weight_level", &v);      cfg->style.weight_level = (uint8_t)(v & 3);
    v = cfg->style.contrast_mode;     find_json_int(buf, "contrast_mode", &v);     cfg->style.contrast_mode = (uint8_t)(v & 3);
    v = cfg->style.letter_spacing_px; find_json_int(buf, "letter_spacing_px", &v); if (v >= -2 && v <= 6) cfg->style.letter_spacing_px = (int8_t)v;
    v = cfg->style.line_height_x100;  find_json_int(buf, "line_height_x100", &v);  if (v >= 120 && v <= 240) cfg->style.line_height_x100 = (uint16_t)v;
    v = cfg->style.para_spacing_x100; find_json_int(buf, "para_spacing_x100", &v); if (v >= 0 && v <= 160) cfg->style.para_spacing_x100 = (uint16_t)v;
    find_json_bool(buf, "first_line_indent_2em", &cfg->style.first_line_indent_2em);
    find_json_bool(buf, "cjk_kinsoku", &cfg->style.cjk_kinsoku);
    find_json_bool(buf, "yakumono_squeeze", &cfg->style.yakumono_squeeze);
    find_json_bool(buf, "pangu_auto_space", &cfg->style.pangu_auto_space);
    find_json_bool(buf, "txt_unwrap_hard_breaks", &cfg->style.txt_unwrap_hard_breaks);
    v = cfg->style.margin_h_px; find_json_int(buf, "margin_h_px", &v); if (v >= 16 && v <= 96) cfg->style.margin_h_px = (uint8_t)v;
    v = cfg->style.margin_v_px; find_json_int(buf, "margin_v_px", &v); if (v >= 16 && v <= 96) cfg->style.margin_v_px = (uint8_t)v;
    find_json_bool(buf, "show_footer", &cfg->style.show_footer);
    hal_psram_free(buf);
    return true;
}

static bool write_config_file(const char *path, const pp_config_t *cfg) {
    char tmp_path[PP_MAX_PATH + 8];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) return false;

    const int deg = (cfg->orientation == EPD_ORIENT_90_LANDSCAPE_R) ? 90
                  : (cfg->orientation == EPD_ORIENT_180_PORTRAIT_L) ? 180
                  : (cfg->orientation == EPD_ORIENT_270_LANDSCAPE_L) ? 270 : 0;

    char esc_font[PP_MAX_NAME * 2];
    json_escape_str(cfg->style.font_file, esc_font, sizeof(esc_font));

    bool ok = fprintf(f,
        "{\n"
        "  \"first_boot_done\": %s,\n"
        "  \"orientation_deg\": %d,\n"
        "  \"landscape_two_column\": %s,\n"
        "  \"ui_follow_reader_font\": %s,\n"
        "  \"epub_image_mode\": %u,\n"
        "  \"gc16_every_n_pages\": %u,\n"
        "  \"sleep_timeout_min\": %u,\n"
        "  \"sleep_screen_style\": %u,\n"
        "  \"sleep_power_mode\": %u,\n"
        "  \"boot_anim_enabled\": %s,\n"
        "  \"dark_mode\": %s,\n"
        "  \"gray8_fast_mode\": %s,\n"
        "  \"power_key_page_turn\": %s,\n"
        "  \"cbz_rtl_manga\": %s,\n"
        "  \"charge_led_enabled\": %s,\n"
        "  \"wifi_pin_required\": %s,\n"
        "  \"auto_rotate\": %s,\n"
        "  \"tz_offset_min\": %d,\n"
        "  \"lib_sort_mode\": %u,\n"
        "  \"wallpaper_index\": %u,\n"
        "  \"cjk_enhance_mode\": %u,\n"
        "  \"active_preset\": %d,\n"
        "  \"current_style\": {\n"
        "    \"font_file\": \"%s\",\n"
        "    \"face_index\": %u,\n"
        "    \"font_size_px\": %u,\n"
        "    \"weight_level\": %u,\n"
        "    \"contrast_mode\": %u,\n"
        "    \"letter_spacing_px\": %d,\n"
        "    \"line_height_x100\": %u,\n"
        "    \"para_spacing_x100\": %u,\n"
        "    \"first_line_indent_2em\": %s,\n"
        "    \"cjk_kinsoku\": %s,\n"
        "    \"yakumono_squeeze\": %s,\n"
        "    \"pangu_auto_space\": %s,\n"
        "    \"txt_unwrap_hard_breaks\": %s,\n"
        "    \"margin_h_px\": %u,\n"
        "    \"margin_v_px\": %u,\n"
        "    \"show_footer\": %s\n"
        "  }\n"
        "}\n",
        cfg->first_boot_done ? "true" : "false",
        deg,
        cfg->landscape_two_column ? "true" : "false",
        cfg->ui_follow_reader_font ? "true" : "false",
        (unsigned)cfg->epub_image_mode,
        (unsigned)cfg->gc16_every_n_pages,
        (unsigned)cfg->sleep_timeout_min,
        (unsigned)cfg->sleep_screen_style,
        (unsigned)cfg->sleep_power_mode,
        cfg->boot_anim_enabled ? "true" : "false",
        cfg->dark_mode ? "true" : "false",
        cfg->gray8_fast_mode ? "true" : "false",
        cfg->power_key_page_turn ? "true" : "false",
        cfg->cbz_rtl_manga ? "true" : "false",
        cfg->charge_led_enabled ? "true" : "false",
        cfg->wifi_pin_required ? "true" : "false",
        cfg->auto_rotate ? "true" : "false",
        (int)cfg->tz_offset_min,
        (unsigned)cfg->lib_sort_mode,
        (unsigned)cfg->wallpaper_index,
        (unsigned)cfg->cjk_enhance_mode,
        (int)cfg->active_preset,
        esc_font,
        (unsigned)cfg->style.face_index,
        (unsigned)cfg->style.font_size_px,
        (unsigned)cfg->style.weight_level,
        (unsigned)cfg->style.contrast_mode,
        (int)cfg->style.letter_spacing_px,
        (unsigned)cfg->style.line_height_x100,
        (unsigned)cfg->style.para_spacing_x100,
        cfg->style.first_line_indent_2em ? "true" : "false",
        cfg->style.cjk_kinsoku ? "true" : "false",
        cfg->style.yakumono_squeeze ? "true" : "false",
        cfg->style.pangu_auto_space ? "true" : "false",
        cfg->style.txt_unwrap_hard_breaks ? "true" : "false",
        (unsigned)cfg->style.margin_h_px,
        (unsigned)cfg->style.margin_v_px,
        cfg->style.show_footer ? "true" : "false"
    ) >= 0;
    return finish_atomic_file(f, tmp_path, path, ok);
}

void pp_store_load_config(pp_config_t *out_cfg) {
    if (!out_cfg) return;
    pp_config_set_defaults(out_cfg);

    char path[PP_MAX_PATH];
    if (hal_storage_is_mounted()) {
        snprintf(path, sizeof(path), "%s/.picopure/config.json", hal_sdcard_root());
        if (read_config_file(path, out_cfg)) return;
    }
    snprintf(path, sizeof(path), "%s/config.json", hal_state_root());
    (void)read_config_file(path, out_cfg);
}

bool pp_store_save_config(const pp_config_t *cfg) {
    if (!cfg) return false;
    char lfs_path[PP_MAX_PATH];
    make_dir_if_missing(hal_state_root());
    snprintf(lfs_path, sizeof(lfs_path), "%s/config.json", hal_state_root());
    bool ok = write_config_file(lfs_path, cfg);

    if (hal_storage_is_mounted()) {
        pp_store_ensure_sd_dirs();
        char sd_path[PP_MAX_PATH];
        snprintf(sd_path, sizeof(sd_path), "%s/.picopure/config.json", hal_sdcard_root());
        ok = write_config_file(sd_path, cfg) || ok;
    }
    return ok;
}

/* ---- ORD-1 progress.tsv 解析与原子更新 / ORD-1 progress.tsv Parser & Writer ---- */

static bool parse_ord_progress_line(char *line, ord_prog_row_t *out) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
    if (len == 0 || line[0] == '#') return false;

    char *cols[14] = { 0 };
    int c = 0;
    char *p = line;
    while (c < 14 && p) {
        cols[c++] = p;
        char *tab = strchr(p, '\t');
        if (tab) {
            *tab = '\0';
            p = tab + 1;
        } else {
            p = NULL;
        }
    }
    if (c < 14) return false;

    memset(out, 0, sizeof(*out));
    strncpy(out->book_id, cols[0], sizeof(out->book_id) - 1);
    strncpy(out->format, cols[1], sizeof(out->format) - 1);
    out->file_size      = (uint32_t)strtoul(cols[2], NULL, 10);
    out->progress_pct   = (uint8_t)strtoul(cols[3], NULL, 10);
    if (out->progress_pct > 100) out->progress_pct = 100;
    strncpy(out->status, cols[4], sizeof(out->status) - 1);
    out->total_read_sec = (uint32_t)strtoul(cols[5], NULL, 10);
    out->read_sessions  = (uint32_t)strtoul(cols[6], NULL, 10);
    out->spine_idx      = (uint32_t)strtoul(cols[7], NULL, 10);
    out->block_idx      = (uint16_t)strtoul(cols[8], NULL, 10);
    out->byte_offset    = (uint32_t)strtoul(cols[9], NULL, 10);
    strncpy(out->updated_at, cols[10], sizeof(out->updated_at) - 1);
    strncpy(out->rel_path, cols[11], sizeof(out->rel_path) - 1);
    strncpy(out->title, cols[12], sizeof(out->title) - 1);
    strncpy(out->chapter, cols[13], sizeof(out->chapter) - 1);
    return true;
}

static int load_ord_progress_table(const char *tsv_path, ord_prog_row_t *rows, int max_rows) {
    FILE *f = fopen_or_recover_tmp(tsv_path);
    if (!f) return 0;
    char line[1024];
    int n = 0;
    while (n < max_rows && fgets(line, sizeof(line), f)) {
        if (parse_ord_progress_line(line, &rows[n])) n++;
    }
    fclose(f);
    return n;
}

static bool save_ord_progress_table(const char *tsv_path, const ord_prog_row_t *rows, int count) {
    char tmp_path[PP_MAX_PATH + 8];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", tsv_path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) return false;

    bool ok = (fprintf(f, "# ORD-1 progress.tsv\n") >= 0) &&
              (fprintf(f, "# book_id\tformat\tfile_size\tprogress_pct\tstatus\ttotal_read_sec\t"
                          "read_sessions\tspine_idx\tblock_idx\tbyte_offset\tupdated_at\trel_path\ttitle\tchapter\n") >= 0);
    for (int i = 0; ok && i < count; ++i) {
        const ord_prog_row_t *r = &rows[i];
        if (fprintf(f, "%s\t%s\t%u\t%u\t%s\t%u\t%u\t%u\t%u\t%u\t%s\t%s\t%s\t%s\n",
                    r->book_id, r->format, (unsigned)r->file_size, (unsigned)r->progress_pct,
                    r->status, (unsigned)r->total_read_sec, (unsigned)r->read_sessions,
                    (unsigned)r->spine_idx, (unsigned)r->block_idx, (unsigned)r->byte_offset,
                    r->updated_at, r->rel_path, r->title, r->chapter) < 0) {
            ok = false;
        }
    }
    return finish_atomic_file(f, tmp_path, tsv_path, ok);
}

static bool upsert_ord_progress(const pp_reading_anchor_t *anc,
                                uint32_t add_sec, bool bump_session,
                                const hal_pmu_status_t *pmu_opt) {
    if (!anc || anc->book_crc32 == 0) return false;

    ord_prog_row_t *rows = (ord_prog_row_t *)hal_psram_alloc(sizeof(ord_prog_row_t) * PP_MAX_BOOK_RECORDS);
    if (!rows) return false;

    char rd_dir[PP_MAX_PATH], tsv_path[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    write_ord1_spec_readme_if_missing(rd_dir);
    snprintf(tsv_path, sizeof(tsv_path), "%s/progress.tsv", rd_dir);

    int n = load_ord_progress_table(tsv_path, rows, PP_MAX_BOOK_RECORDS);
    char target_id[12];
    snprintf(target_id, sizeof(target_id), "%08x", (unsigned)anc->book_crc32);

    char rel_p[PP_MAX_PATH], clean_t[PP_MAX_NAME], clean_c[PP_MAX_NAME];
    to_sd_rel_path(anc->book_path, rel_p, sizeof(rel_p));
    sanitize_tsv_cell(anc->book_title[0] ? anc->book_title : "未命名书籍", clean_t, sizeof(clean_t));
    sanitize_tsv_cell(anc->chapter_name[0] ? anc->chapter_name : "正文", clean_c, sizeof(clean_c));

    char ymd[12], iso[20];
    format_pmu_date(pmu_opt, ymd, iso);

    uint32_t fsz = anc->file_size ? anc->file_size : probe_file_size_u32(anc->book_path);

    // 两阶段查找：优先精确匹配 book_id；未命中时再按 rel_path + file_size 一致回退，避免覆盖异书或重复行。
    // Two-pass match: exact book_id first, then fallback to rel_path + matching file_size per ORD-1 §3.
    int hit = -1;
    for (int i = 0; i < n; ++i) {
        if (strcasecmp(rows[i].book_id, target_id) == 0) {
            hit = i;
            break;
        }
    }
    if (hit < 0 && rel_p[0]) {
        for (int i = 0; i < n; ++i) {
            if (strcmp(rows[i].rel_path, rel_p) == 0 &&
                (fsz == 0 || rows[i].file_size == 0 || rows[i].file_size == fsz)) {
                hit = i;
                break;
            }
        }
    }

    ord_prog_row_t updated;
    memset(&updated, 0, sizeof(updated));
    if (hit >= 0) {
        updated = rows[hit];
    } else {
        updated.read_sessions = 1;
    }

    strncpy(updated.book_id, target_id, sizeof(updated.book_id) - 1);
    strncpy(updated.format, infer_format_code(anc->book_path, anc->format), sizeof(updated.format) - 1);
    if (fsz > 0) updated.file_size = fsz;
    updated.progress_pct = anc->progress_pct > 100 ? 100 : anc->progress_pct;
    snprintf(updated.status, sizeof(updated.status), "%s",
             updated.progress_pct >= 100 ? "finished" : (updated.progress_pct > 0 ? "reading" : "unread"));

    if (anc->total_read_sec > updated.total_read_sec) updated.total_read_sec = anc->total_read_sec;
    updated.total_read_sec += add_sec;
    if (bump_session && hit >= 0) updated.read_sessions++;
    if (updated.read_sessions == 0) updated.read_sessions = 1;

    updated.spine_idx   = anc->spine_index;
    updated.block_idx   = anc->block_index;
    updated.byte_offset = anc->byte_offset;
    strncpy(updated.updated_at, iso, sizeof(updated.updated_at) - 1);
    if (rel_p[0]) strncpy(updated.rel_path, rel_p, sizeof(updated.rel_path) - 1);
    strncpy(updated.title, clean_t, sizeof(updated.title) - 1);
    strncpy(updated.chapter, clean_c, sizeof(updated.chapter) - 1);

    // 将最新阅读的书籍置顶于第 0 行，便于任何第三方固件读取首行即获知最近在读书籍！
    // Move the most recently updated book to row 0 for O(1) recent-book discovery.
    if (hit >= 0) {
        for (int k = hit; k > 0; --k) rows[k] = rows[k - 1];
        rows[0] = updated;
    } else {
        int move_n = (n < PP_MAX_BOOK_RECORDS) ? n : (PP_MAX_BOOK_RECORDS - 1);
        for (int k = move_n; k > 0; --k) rows[k] = rows[k - 1];
        rows[0] = updated;
        if (n < PP_MAX_BOOK_RECORDS) n++;
    }

    bool ok = save_ord_progress_table(tsv_path, rows, n);
    hal_psram_free(rows);
    return ok;
}

/* ---- 双备份抗掉电阅读锚点 (.pos + LittleFS + ORD-1) ---- */
/* ---- Dual-Backup Power-Loss Resilient Session Store ---- */

static bool write_anchor_atomic(const char *path, const pp_reading_anchor_t *anc) {
    char tmp[PP_MAX_PATH + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    pp_reading_anchor_t copy = *anc;
    copy.magic = PP_SESSION_MAGIC;
    bool ok = (fwrite(&copy, sizeof(copy), 1, f) == 1);
    return finish_atomic_file(f, tmp, path, ok);
}

static bool read_anchor_file(const char *path, pp_reading_anchor_t *out) {
    FILE *f = fopen_or_recover_tmp(path);
    if (!f) return false;
    pp_reading_anchor_t tmp;
    bool ok = (fread(&tmp, sizeof(tmp), 1, f) == 1) && (tmp.magic == PP_SESSION_MAGIC);
    fclose(f);
    if (ok && out) *out = tmp;
    return ok;
}

static void ord_row_to_anchor(const ord_prog_row_t *r, pp_reading_anchor_t *out) {
    memset(out, 0, sizeof(*out));
    out->magic          = PP_SESSION_MAGIC;
    out->book_crc32     = (uint32_t)strtoul(r->book_id, NULL, 16);
    out->file_size      = r->file_size;
    strncpy(out->format, r->format, sizeof(out->format) - 1);
    if (r->rel_path[0] == '/') {
        // 绝对路径（如内置 /assets/welcome_guide.epub）直接保留，不拼接 /sdcard 前缀。
        // Preserve absolute non-SD paths (e.g. built-in /assets/welcome_guide.epub) directly.
        strncpy(out->book_path, r->rel_path, sizeof(out->book_path) - 1);
    } else if (r->rel_path[0]) {
        if (hal_storage_is_mounted()) {
            snprintf(out->book_path, sizeof(out->book_path), "%s/%s", hal_sdcard_root(), r->rel_path);
        }
        // 兼容历史版本写入的 "assets/welcome_guide.epub"：若 SD 路径不存在则回退到内置资产根路径。
        // Backward-compat for legacy "assets/welcome_guide.epub": fallback to hal_assets_root().
        if (strstr(r->rel_path, "welcome_guide.epub") != NULL) {
            struct stat st;
            if (!out->book_path[0] || stat(out->book_path, &st) != 0) {
                snprintf(out->book_path, sizeof(out->book_path), "%s/welcome_guide.epub", hal_assets_root());
            }
        }
    }
    strncpy(out->book_title, r->title, sizeof(out->book_title) - 1);
    strncpy(out->chapter_name, r->chapter, sizeof(out->chapter_name) - 1);
    out->spine_index    = r->spine_idx;
    out->block_index    = r->block_idx;
    out->byte_offset    = r->byte_offset;
    out->progress_pct   = r->progress_pct;
    out->total_read_sec = r->total_read_sec;
    out->read_sessions  = r->read_sessions;
}

static bool bump_daily_stats(const char *ymd, uint32_t add_sec, uint32_t add_pages,
                             uint32_t add_excerpts, uint32_t book_crc);

bool pp_store_save_progress_and_activity(const pp_reading_anchor_t *anchor,
                                         uint32_t add_read_sec, uint32_t add_pages,
                                         bool new_session,
                                         const hal_pmu_status_t *pmu_opt) {
    if (!anchor || anchor->book_crc32 == 0) return false;
    make_dir_if_missing(hal_state_root());

    // 始终与磁盘已有累计时长与场次取最大值后再叠加本次增量，避免中间 flush 后被旧内存值覆盖回退。
    // Always merge max(disk, memory) for total_read_sec & read_sessions before adding deltas.
    pp_reading_anchor_t merged = *anchor;
    pp_reading_anchor_t prev;
    if (pp_store_load_progress_by_path(anchor->book_path, anchor->book_crc32, &prev)) {
        if (prev.total_read_sec > merged.total_read_sec) {
            merged.total_read_sec = prev.total_read_sec;
        }
        if (prev.read_sessions > merged.read_sessions) {
            merged.read_sessions = prev.read_sessions;
        }
    }
    merged.total_read_sec += add_read_sec;
    if (new_session) {
        merged.read_sessions = merged.read_sessions ? (merged.read_sessions + 1U) : 1U;
    }

    char lfs_last[PP_MAX_PATH];
    snprintf(lfs_last, sizeof(lfs_last), "%s/last_session.bin", hal_state_root());
    bool ok_lfs = write_anchor_atomic(lfs_last, &merged);

    char lfs_pos[PP_MAX_PATH];
    snprintf(lfs_pos, sizeof(lfs_pos), "%s/p_%08x.pos", hal_state_root(), (unsigned)anchor->book_crc32);
    (void)write_anchor_atomic(lfs_pos, &merged);

    bool ok_sd = false;
    if (hal_storage_is_mounted()) {
        pp_store_ensure_sd_dirs();
        char sd_pos[PP_MAX_PATH];
        snprintf(sd_pos, sizeof(sd_pos), "%s/.picopure/progress/%08x.pos",
                 hal_sdcard_root(), (unsigned)anchor->book_crc32);
        ok_sd = write_anchor_atomic(sd_pos, &merged);
    }

    if (add_read_sec > 0 || add_pages > 0) {
        char ymd[12], iso[20];
        format_pmu_date(pmu_opt, ymd, iso);
        (void)bump_daily_stats(ymd, add_read_sec, add_pages, 0, anchor->book_crc32);
    }

    // merged.total_read_sec 已含本次 add_read_sec，故此处传 add_sec=0 避免重复累加。
    // merged.total_read_sec already includes add_read_sec; pass 0 to avoid double-counting.
    bool ok_ord = upsert_ord_progress(&merged, 0, new_session, pmu_opt);
    return ok_lfs || ok_sd || ok_ord;
}

bool pp_store_save_progress(const pp_reading_anchor_t *anchor) {
    return pp_store_save_progress_and_activity(anchor, 0, 0, false, NULL);
}

bool pp_store_load_progress_by_path(const char *full_path, uint32_t book_crc32,
                                    pp_reading_anchor_t *out_anchor) {
    if (!out_anchor) return false;

    // 1. 优先从 ORD-1 /ReadingData/progress.tsv 查询（直接兼容其他固件写入的进度与累计时长！）
    // 1. Prefer ORD-1 /ReadingData/progress.tsv so progress updated by other firmwares is honored!
    char rd_dir[PP_MAX_PATH], tsv_path[PP_MAX_PATH], rel_p[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(tsv_path, sizeof(tsv_path), "%s/progress.tsv", rd_dir);
    to_sd_rel_path(full_path, rel_p, sizeof(rel_p));
    uint32_t disk_sz = probe_file_size_u32(full_path);

    FILE *f = fopen_or_recover_tmp(tsv_path);
    if (f) {
        char target_id[12];
        snprintf(target_id, sizeof(target_id), "%08x", (unsigned)book_crc32);
        char line[1024];
        ord_prog_row_t row, path_fallback;
        bool has_path_fallback = false;
        while (fgets(line, sizeof(line), f)) {
            if (!parse_ord_progress_line(line, &row)) continue;
            if (book_crc32 != 0 && strcasecmp(row.book_id, target_id) == 0) {
                fclose(f);
                ord_row_to_anchor(&row, out_anchor);
                if (full_path && full_path[0]) {
                    strncpy(out_anchor->book_path, full_path, sizeof(out_anchor->book_path) - 1);
                }
                out_anchor->book_crc32 = book_crc32;
                return true;
            }
            if (!has_path_fallback && rel_p[0] && strcmp(row.rel_path, rel_p) == 0 &&
                (disk_sz == 0 || row.file_size == 0 || row.file_size == disk_sz)) {
                path_fallback = row;
                has_path_fallback = true;
            }
        }
        fclose(f);
        if (has_path_fallback) {
            ord_row_to_anchor(&path_fallback, out_anchor);
            if (full_path && full_path[0]) {
                strncpy(out_anchor->book_path, full_path, sizeof(out_anchor->book_path) - 1);
            }
            if (book_crc32 != 0) out_anchor->book_crc32 = book_crc32;
            return true;
        }
    }

    // 2. 回退至 .pos 二进制锚点与芯片内部 LittleFS 双备份镜像。
    if (book_crc32 == 0) return false;
    char path[PP_MAX_PATH];
    if (hal_storage_is_mounted()) {
        snprintf(path, sizeof(path), "%s/.picopure/progress/%08x.pos",
                 hal_sdcard_root(), (unsigned)book_crc32);
        if (read_anchor_file(path, out_anchor)) return true;
    }
    snprintf(path, sizeof(path), "%s/p_%08x.pos", hal_state_root(), (unsigned)book_crc32);
    return read_anchor_file(path, out_anchor);
}

bool pp_store_load_progress(uint32_t book_crc32, pp_reading_anchor_t *out_anchor) {
    return pp_store_load_progress_by_path(NULL, book_crc32, out_anchor);
}

int pp_store_load_progress_summaries(pp_book_record_t *out_list, int max_count) {
    if (!out_list || max_count <= 0) return 0;
    char rd_dir[PP_MAX_PATH], tsv_path[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(tsv_path, sizeof(tsv_path), "%s/progress.tsv", rd_dir);

    FILE *f = fopen_or_recover_tmp(tsv_path);
    if (!f) return 0;

    char line[1024];
    ord_prog_row_t row;
    int count = 0;
    while (count < max_count && fgets(line, sizeof(line), f)) {
        if (!parse_ord_progress_line(line, &row)) continue;
        pp_book_record_t *dst = &out_list[count++];
        memset(dst, 0, sizeof(*dst));
        dst->book_crc32     = (uint32_t)strtoul(row.book_id, NULL, 16);
        strncpy(dst->title, row.title, sizeof(dst->title) - 1);
        strncpy(dst->rel_path, row.rel_path, sizeof(dst->rel_path) - 1);
        strncpy(dst->format, row.format, sizeof(dst->format) - 1);
        dst->progress_pct   = row.progress_pct;
        dst->total_read_sec = row.total_read_sec;
        dst->read_sessions  = row.read_sessions;
        strncpy(dst->updated_at, row.updated_at, sizeof(dst->updated_at) - 1);
    }
    fclose(f);
    return count;
}

bool pp_store_load_last_session(pp_reading_anchor_t *out_anchor) {
    if (!out_anchor) return false;

    // 1. 先查 LittleFS 快速会话快照
    char lfs_last[PP_MAX_PATH];
    snprintf(lfs_last, sizeof(lfs_last), "%s/last_session.bin", hal_state_root());
    if (read_anchor_file(lfs_last, out_anchor)) {
        FILE *f = fopen(out_anchor->book_path, "rb");
        if (f) {
            fclose(f);
            // 同步补齐 ORD-1 中的最新阅读位置与累计时长（兼容跨固件续读）。
            // Sync latest ORD-1 progress position & cumulative duration for cross-firmware resume.
            pp_reading_anchor_t ord_copy;
            if (pp_store_load_progress_by_path(out_anchor->book_path, out_anchor->book_crc32, &ord_copy)) {
                out_anchor->progress_pct   = ord_copy.progress_pct;
                out_anchor->spine_index    = ord_copy.spine_index;
                out_anchor->block_index    = ord_copy.block_index;
                out_anchor->byte_offset    = ord_copy.byte_offset;
                if (ord_copy.chapter_name[0]) {
                    strncpy(out_anchor->chapter_name, ord_copy.chapter_name, sizeof(out_anchor->chapter_name) - 1);
                }
                out_anchor->total_read_sec = ord_copy.total_read_sec;
                out_anchor->read_sessions  = ord_copy.read_sessions;
            }
            return true;
        }
    }

    // 2. 若其他固件在 TF 卡 /ReadingData/progress.tsv 写入了首行最近阅读记录，自动识别接续！
    char rd_dir[PP_MAX_PATH], tsv_path[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(tsv_path, sizeof(tsv_path), "%s/progress.tsv", rd_dir);
    FILE *ft = fopen_or_recover_tmp(tsv_path);
    if (ft) {
        char line[1024];
        ord_prog_row_t row;
        while (fgets(line, sizeof(line), ft)) {
            if (!parse_ord_progress_line(line, &row)) continue;
            ord_row_to_anchor(&row, out_anchor);
            FILE *fb = fopen(out_anchor->book_path, "rb");
            if (fb) {
                fclose(fb);
                fclose(ft);
                return true;
            }
        }
        fclose(ft);
    }
    return false;
}

/* ---- ORD-1 daily_stats.tsv 与 26 周阅读热力图聚合 / Daily Stats & 26-Week Heatmap ---- */

static int load_daily_rows(const char *path, daily_row_t *rows, int max_rows) {
    FILE *f = fopen_or_recover_tmp(path);
    if (!f || max_rows <= 0) {
        if (f) fclose(f);
        return 0;
    }
    char line[256];
    int n = 0;
    // 滑动窗口保留末尾最新的 max_rows 条日期记录，避免超过 400 天后截断丢失近期统计与热力图！
    // Sliding window retains the newest max_rows daily entries so >400-day logs never drop recent stats.
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        daily_row_t r = { 0 };
        unsigned s = 0, p = 0, e = 0, b = 0;
        if (sscanf(line, "%10s\t%u\t%u\t%u\t%u", r.date, &s, &p, &e, &b) >= 2) {
            r.read_sec       = s;
            r.pages_turned   = p;
            r.excerpts_added = e;
            r.books_touched  = b ? b : 1U;
            if (n < max_rows) {
                rows[n++] = r;
            } else {
                memmove(&rows[0], &rows[1], (size_t)(max_rows - 1) * sizeof(daily_row_t));
                rows[max_rows - 1] = r;
            }
        }
    }
    fclose(f);
    return n;
}

static bool save_daily_rows(const char *path, const daily_row_t *rows, int count) {
    char tmp[PP_MAX_PATH + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = (fprintf(f, "# ORD-1 daily_stats.tsv\n") >= 0) &&
              (fprintf(f, "# date\tread_sec\tpages_turned\texcerpts_added\tbooks_touched\n") >= 0);
    for (int i = 0; ok && i < count; ++i) {
        if (fprintf(f, "%s\t%u\t%u\t%u\t%u\n",
                    rows[i].date,
                    (unsigned)rows[i].read_sec,
                    (unsigned)rows[i].pages_turned,
                    (unsigned)rows[i].excerpts_added,
                    (unsigned)rows[i].books_touched) < 0) {
            ok = false;
        }
    }
    return finish_atomic_file(f, tmp, path, ok);
}

static bool bump_daily_stats(const char *ymd, uint32_t add_sec, uint32_t add_pages,
                             uint32_t add_excerpts, uint32_t book_crc) {
    daily_row_t *rows = (daily_row_t *)hal_psram_alloc(sizeof(daily_row_t) * MAX_DAILY_ROWS);
    if (!rows) return false;

    char rd_dir[PP_MAX_PATH], path[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(path, sizeof(path), "%s/daily_stats.tsv", rd_dir);

    int n = load_daily_rows(path, rows, MAX_DAILY_ROWS);
    int hit = -1;
    for (int i = n - 1; i >= 0; --i) {
        if (strcmp(rows[i].date, ymd) == 0) {
            hit = i;
            break;
        }
    }

    bool new_book_today = (book_crc != 0) &&
                          (strcmp(s_last_day_str, ymd) != 0 || s_last_day_book_crc != book_crc);
    if (book_crc != 0) {
        strncpy(s_last_day_str, ymd, sizeof(s_last_day_str) - 1);
        s_last_day_book_crc = book_crc;
    }

    if (hit >= 0) {
        rows[hit].read_sec       += add_sec;
        rows[hit].pages_turned   += add_pages;
        rows[hit].excerpts_added += add_excerpts;
        if (new_book_today) rows[hit].books_touched++;
    } else {
        if (n >= MAX_DAILY_ROWS) {
            memmove(&rows[0], &rows[1], (size_t)(MAX_DAILY_ROWS - 1) * sizeof(daily_row_t));
            n = MAX_DAILY_ROWS - 1;
        }
        daily_row_t r = { 0 };
        strncpy(r.date, ymd, sizeof(r.date) - 1);
        r.read_sec       = add_sec;
        r.pages_turned   = add_pages;
        r.excerpts_added = add_excerpts;
        r.books_touched  = 1U;
        rows[n++] = r;
    }

    bool ok = save_daily_rows(path, rows, n);
    hal_psram_free(rows);
    return ok;
}

bool pp_store_record_reading_activity(const pp_reading_anchor_t *anchor_opt,
                                      uint32_t add_read_sec, uint32_t add_pages,
                                      bool new_session,
                                      const hal_pmu_status_t *pmu_opt) {
    char ymd[12], iso[20];
    format_pmu_date(pmu_opt, ymd, iso);

    bool ok1 = false;
    if (add_read_sec > 0 || add_pages > 0) {
        ok1 = bump_daily_stats(ymd, add_read_sec, add_pages, 0,
                               anchor_opt ? anchor_opt->book_crc32 : 0);
    }
    bool ok2 = false;
    if (anchor_opt && anchor_opt->book_crc32 != 0 && (add_read_sec > 0 || new_session)) {
        ok2 = upsert_ord_progress(anchor_opt, add_read_sec, new_session, pmu_opt);
    }
    return ok1 || ok2;
}

static uint8_t sec_to_heatmap_level(uint32_t sec) {
    if (sec == 0)     return 0;
    if (sec < 600U)   return 1; // < 10 min
    if (sec < 1800U)  return 2; // 10..29 min
    if (sec < 3600U)  return 3; // 30..59 min
    return 4;                   // >= 60 min
}

#define PP_EXCERPT_LINE_BUF_CAP 2560U

static void drain_rest_of_line(FILE *f, const char *buf) {
    if (!f || !buf) return;
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') return;
    int ch;
    while ((ch = fgetc(f)) != EOF && ch != '\n') {}
}

bool pp_store_load_stats_overview(const hal_pmu_status_t *pmu_opt, pp_stats_overview_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    char ymd_today[12], iso_now[20];
    format_pmu_date(pmu_opt, ymd_today, iso_now);
    int32_t today_day = parse_ymd_to_days(ymd_today);

    char rd_dir[PP_MAX_PATH], daily_p[PP_MAX_PATH], prog_p[PP_MAX_PATH], exc_p[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(daily_p, sizeof(daily_p), "%s/daily_stats.tsv", rd_dir);
    snprintf(prog_p,  sizeof(prog_p),  "%s/progress.tsv",    rd_dir);
    snprintf(exc_p,   sizeof(exc_p),   "%s/excerpts.jsonl",  rd_dir);

    // 1. 聚合 daily_stats.tsv 与 182 天热力图 + 连续打卡天数（先按日期升序排序并去重合并）
    daily_row_t *drows = (daily_row_t *)hal_psram_alloc(sizeof(daily_row_t) * MAX_DAILY_ROWS);
    if (drows) {
        int nd = load_daily_rows(daily_p, drows, MAX_DAILY_ROWS);
        // 插入排序按公历日期升序排列，防止外部乱序行破坏连续阅读天数统计。
        // Sort daily_stats rows ascending by civil date so out-of-order rows never break streaks.
        for (int i = 1; i < nd; ++i) {
            daily_row_t key = drows[i];
            int32_t key_day = parse_ymd_to_days(key.date);
            int j = i - 1;
            while (j >= 0 && parse_ymd_to_days(drows[j].date) > key_day) {
                drows[j + 1] = drows[j];
                j--;
            }
            drows[j + 1] = key;
        }
        // 合并相同日期的重复行 / Deduplicate & merge rows sharing the same date
        int uniq = 0;
        for (int i = 0; i < nd; ++i) {
            if (uniq > 0 && strcmp(drows[uniq - 1].date, drows[i].date) == 0) {
                drows[uniq - 1].read_sec       += drows[i].read_sec;
                drows[uniq - 1].pages_turned   += drows[i].pages_turned;
                drows[uniq - 1].excerpts_added += drows[i].excerpts_added;
                drows[uniq - 1].books_touched  += drows[i].books_touched;
            } else {
                drows[uniq++] = drows[i];
            }
        }
        nd = uniq;

        // 若存在更新于 today_day 之后的真实日期（如 RTC 未对准时），以表中最大日期对齐热力图右端
        for (int i = 0; i < nd; ++i) {
            int32_t d = parse_ymd_to_days(drows[i].date);
            if (d > today_day) today_day = d;
        }

        int32_t prev_active_day = -999999;
        uint16_t run_streak = 0;
        for (int i = 0; i < nd; ++i) {
            uint32_t sec = drows[i].read_sec;
            out->total_read_sec += sec;
            out->total_pages    += drows[i].pages_turned;
            if (strcmp(drows[i].date, ymd_today) == 0) {
                out->today_read_sec = sec;
                out->today_pages    = drows[i].pages_turned;
            }
            if (sec > 0 || drows[i].pages_turned > 0) {
                out->active_days++;
                int32_t d = parse_ymd_to_days(drows[i].date);
                if (d >= 0) {
                    int32_t diff_from_today = today_day - d;
                    if (diff_from_today >= 0 && diff_from_today < PP_HEATMAP_DAYS) {
                        int slot = (PP_HEATMAP_DAYS - 1) - (int)diff_from_today;
                        uint8_t lv = sec_to_heatmap_level(sec ? sec : 60U);
                        if (lv > out->heatmap[slot]) out->heatmap[slot] = lv;
                    }
                    if (d == prev_active_day + 1) run_streak++;
                    else if (d != prev_active_day) run_streak = 1;
                    if (run_streak > out->longest_streak) out->longest_streak = run_streak;
                    prev_active_day = d;
                }
            }
        }
        if (prev_active_day >= today_day - 1) {
            out->current_streak = run_streak;
        }
        hal_psram_free(drows);
    }

    // 2. 聚合 progress.tsv（在读/读完本数 + 最近书籍时长列表）
    ord_prog_row_t *prows = (ord_prog_row_t *)hal_psram_alloc(sizeof(ord_prog_row_t) * PP_MAX_BOOK_RECORDS);
    if (prows) {
        int np = load_ord_progress_table(prog_p, prows, PP_MAX_BOOK_RECORDS);
        uint32_t prog_sum_sec = 0;
        for (int i = 0; i < np; ++i) {
            if (prows[i].progress_pct >= 100 || strcmp(prows[i].status, "finished") == 0) {
                out->books_finished++;
            } else if (prows[i].progress_pct > 0 || prows[i].total_read_sec > 0) {
                out->books_reading++;
            }
            prog_sum_sec += prows[i].total_read_sec;
            if (out->recent_book_count < 6) {
                pp_book_record_t *dst = &out->recent_books[out->recent_book_count++];
                dst->book_crc32     = (uint32_t)strtoul(prows[i].book_id, NULL, 16);
                strncpy(dst->title, prows[i].title, sizeof(dst->title) - 1);
                strncpy(dst->rel_path, prows[i].rel_path, sizeof(dst->rel_path) - 1);
                strncpy(dst->format, prows[i].format, sizeof(dst->format) - 1);
                dst->progress_pct   = prows[i].progress_pct;
                dst->total_read_sec = prows[i].total_read_sec;
                dst->read_sessions  = prows[i].read_sessions;
                strncpy(dst->updated_at, prows[i].updated_at, sizeof(dst->updated_at) - 1);
            }
        }
        if (prog_sum_sec > out->total_read_sec) out->total_read_sec = prog_sum_sec;
        hal_psram_free(prows);
    }

    // 3. 统计 excerpts.jsonl 总摘录条数（兼容断电 .tmp 恢复与大行安全排空）
    FILE *fe = fopen_or_recover_tmp(exc_p);
    if (fe) {
        char *line = (char *)hal_psram_alloc(PP_EXCERPT_LINE_BUF_CAP);
        if (line) {
            while (fgets(line, (int)PP_EXCERPT_LINE_BUF_CAP, fe)) {
                drain_rest_of_line(fe, line);
                if (line[0] == '{') out->total_excerpts++;
            }
            hal_psram_free(line);
        }
        fclose(fe);
    }
    return true;
}

/* ---- ORD-1 excerpts.jsonl 结构化句子摘录与 读书摘录.md 双写 ---- */

static bool parse_excerpt_jsonl_line(const char *line, pp_excerpt_t *out) {
    if (!line || line[0] != '{' || !out) return false;
    memset(out, 0, sizeof(*out));
    char book_hex[16] = { 0 };
    int v_pct = 0, v_sp = 0, v_blk = 0, v_off = 0, v_len = 0;

    find_json_str(line, "id", out->id, sizeof(out->id));
    find_json_str(line, "book_id", book_hex, sizeof(book_hex));
    out->book_crc32 = (uint32_t)strtoul(book_hex, NULL, 16);
    find_json_str(line, "title", out->title, sizeof(out->title));
    find_json_str(line, "chapter", out->chapter, sizeof(out->chapter));
    find_json_int(line, "pct", &v_pct);     out->progress_pct = (uint8_t)v_pct;
    find_json_int(line, "spine", &v_sp);    out->spine_index  = (uint32_t)v_sp;
    find_json_int(line, "block", &v_blk);   out->block_index  = (uint16_t)v_blk;
    find_json_int(line, "offset", &v_off);  out->offset       = (uint32_t)v_off;
    find_json_int(line, "len", &v_len);     out->char_len     = (uint16_t)v_len;
    find_json_str(line, "created_at", out->created_at, sizeof(out->created_at));
    find_json_str(line, "text", out->text, sizeof(out->text));
    find_json_str(line, "note", out->note, sizeof(out->note));
    return out->text[0] != '\0';
}

static void append_markdown_mirror(const char *book_title, const char *chapter_name,
                                   uint8_t progress_pct, const char *body_utf8,
                                   const char *note_utf8, const hal_pmu_status_t *pmu_opt) {
    char md_path[PP_MAX_PATH];
    if (hal_storage_is_mounted()) {
        snprintf(md_path, sizeof(md_path), "%s/读书摘录.md", hal_sdcard_root());
    } else {
        make_dir_if_missing(hal_state_root());
        snprintf(md_path, sizeof(md_path), "%s/读书摘录.md", hal_state_root());
    }

    char clean_title[PP_MAX_NAME];
    snprintf(clean_title, sizeof(clean_title), "%s",
             (book_title && book_title[0]) ? book_title : "墨简笔记");
    char *dot = strrchr(clean_title, '.');
    if (dot && (strcasecmp(dot, ".txt") == 0 || strcasecmp(dot, ".epub") == 0 ||
                strcasecmp(dot, ".md") == 0 || strcasecmp(dot, ".mobi") == 0 ||
                strcasecmp(dot, ".fb2") == 0 || strcasecmp(dot, ".rtf") == 0 ||
                strcasecmp(dot, ".html") == 0)) {
        *dot = '\0';
    }

    char heading_line[160];
    snprintf(heading_line, sizeof(heading_line), "## 《%s》", clean_title);

    bool has_heading = false;
    FILE *fr = fopen(md_path, "rb");
    if (fr) {
        if (fseek(fr, 0, SEEK_END) == 0) {
            long sz = ftell(fr);
            long tail = sz > 8192L ? 8192L : sz;
            if (tail > 0 && fseek(fr, sz - tail, SEEK_SET) == 0) {
                char *tail_buf = (char *)hal_psram_alloc((size_t)tail + 1U);
                if (tail_buf) {
                    size_t n = fread(tail_buf, 1, (size_t)tail, fr);
                    tail_buf[n] = '\0';
                    // 仅当文件末尾最后一个 "## " 书名标题与本书一致时才省略标题，避免 A->B->A 切书归错类。
                    // Omit heading only if the LAST "## " section heading in the file matches this book.
                    const char *last_h = NULL;
                    const char *scan = tail_buf;
                    if (strncmp(scan, "## ", 3) == 0) last_h = scan;
                    while ((scan = strstr(scan, "\n## ")) != NULL) {
                        last_h = scan + 1;
                        scan += 4;
                    }
                    if (last_h) {
                        size_t hlen = strlen(heading_line);
                        if (strncmp(last_h, heading_line, hlen) == 0 &&
                            (last_h[hlen] == '\n' || last_h[hlen] == '\r' || last_h[hlen] == '\0')) {
                            has_heading = true;
                        }
                    }
                    hal_psram_free(tail_buf);
                }
            }
        }
        fclose(fr);
    }

    FILE *fa = fopen(md_path, "ab");
    if (!fa) return;
    if (!has_heading) fprintf(fa, "\n%s\n\n", heading_line);
    fprintf(fa, "> %s\n", body_utf8);
    if (note_utf8 && note_utf8[0]) fprintf(fa, "> *批注：%s*\n", note_utf8);
    if (pmu_opt && pmu_opt->year >= 2024) {
        fprintf(fa, "> — *%s · 进度 %u%% · %04u-%02u-%02u %02u:%02u*\n\n",
                (chapter_name && chapter_name[0]) ? chapter_name : "正文",
                (unsigned)progress_pct,
                (unsigned)pmu_opt->year, (unsigned)pmu_opt->month, (unsigned)pmu_opt->day,
                (unsigned)pmu_opt->hour, (unsigned)pmu_opt->minute);
    } else {
        fprintf(fa, "> — *%s · 进度 %u%%*\n\n",
                (chapter_name && chapter_name[0]) ? chapter_name : "正文",
                (unsigned)progress_pct);
    }
    fclose(fa);
}

bool pp_store_save_excerpt(const pp_excerpt_t *excerpt, const hal_pmu_status_t *pmu_opt) {
    if (!excerpt || !excerpt->text[0]) return false;

    char ymd[12], iso[20];
    format_pmu_date(pmu_opt, ymd, iso);

    pp_excerpt_t item = *excerpt;
    if (!item.created_at[0]) strncpy(item.created_at, iso, sizeof(item.created_at) - 1);
    if (!item.id[0]) {
        uint32_t h = 0xFFFFFFFFU;
        h = crc32_step(h, (const uint8_t *)&item.book_crc32, 4);
        h = crc32_step(h, (const uint8_t *)&item.spine_index, 4);
        h = crc32_step(h, (const uint8_t *)&item.offset, 4);
        h = crc32_step(h, (const uint8_t *)item.text, strlen(item.text));
        snprintf(item.id, sizeof(item.id), "%08x", (unsigned)(~h));
    }

    char rd_dir[PP_MAX_PATH], exc_path[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    write_ord1_spec_readme_if_missing(rd_dir);
    snprintf(exc_path, sizeof(exc_path), "%s/excerpts.jsonl", rd_dir);

    typedef struct {
        char line[PP_EXCERPT_LINE_BUF_CAP];
        char e_title[200];
        char e_chap[200];
        char e_text[1024];
        char e_note[260];
    } exc_save_scratch_t;

    exc_save_scratch_t *sc = (exc_save_scratch_t *)hal_psram_alloc(sizeof(exc_save_scratch_t));
    if (!sc) return false;

    // 幂等去重：先经 fopen_or_recover_tmp 恢复可能遗留的 .tmp，防止追加新建空文件覆盖旧摘录！
    // Recover any stranded .tmp before deduplicating & appending so power-loss never shadows prior excerpts.
    FILE *chk = fopen_or_recover_tmp(exc_path);
    if (chk) {
        while (fgets(sc->line, sizeof(sc->line), chk)) {
            drain_rest_of_line(chk, sc->line);
            char rec_id[24] = { 0 };
            find_json_str(sc->line, "id", rec_id, sizeof(rec_id));
            if (rec_id[0] && strcmp(rec_id, item.id) == 0) {
                fclose(chk);
                hal_psram_free(sc);
                return true;
            }
        }
        fclose(chk);
    }

    json_escape_str(item.title[0] ? item.title : "未命名书籍", sc->e_title, sizeof(sc->e_title));
    json_escape_str(item.chapter[0] ? item.chapter : "正文", sc->e_chap, sizeof(sc->e_chap));
    json_escape_str(item.text, sc->e_text, sizeof(sc->e_text));
    json_escape_str(item.note, sc->e_note, sizeof(sc->e_note));

    FILE *fa = fopen(exc_path, "ab");
    if (!fa) {
        hal_psram_free(sc);
        return false;
    }
    bool wr_ok = fprintf(fa,
        "{\"v\":1,\"id\":\"%s\",\"book_id\":\"%08x\",\"title\":\"%s\",\"chapter\":\"%s\","
        "\"pct\":%u,\"spine\":%u,\"block\":%u,\"offset\":%u,\"len\":%u,"
        "\"created_at\":\"%s\",\"text\":\"%s\",\"note\":\"%s\"}\n",
        item.id, (unsigned)item.book_crc32, sc->e_title, sc->e_chap,
        (unsigned)item.progress_pct, (unsigned)item.spine_index,
        (unsigned)item.block_index, (unsigned)item.offset, (unsigned)item.char_len,
        item.created_at, sc->e_text, sc->e_note
    ) >= 0;
    if (ferror(fa) || fflush(fa) != 0) wr_ok = false;
    if (fclose(fa) != 0) wr_ok = false;
    hal_psram_free(sc);
    if (!wr_ok) return false;

    append_markdown_mirror(item.title, item.chapter, item.progress_pct,
                           item.text, item.note, pmu_opt);
    (void)bump_daily_stats(ymd, 0, 0, 1U, item.book_crc32);
    return true;
}

int pp_store_load_excerpts(uint32_t filter_book_crc32, pp_excerpt_t *out_list, int max_count) {
    if (!out_list || max_count <= 0) return 0;

    char rd_dir[PP_MAX_PATH], exc_path[PP_MAX_PATH];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(exc_path, sizeof(exc_path), "%s/excerpts.jsonl", rd_dir);

    FILE *f = fopen_or_recover_tmp(exc_path);
    if (!f) return 0;

    char *line = (char *)hal_psram_alloc(PP_EXCERPT_LINE_BUF_CAP);
    if (!line) {
        fclose(f);
        return 0;
    }

    // 环形读取并倒序翻转为最新摘录在前（>=2560B 缓冲完整容纳转义后长摘录）
    int count = 0;
    pp_excerpt_t parsed;
    while (fgets(line, (int)PP_EXCERPT_LINE_BUF_CAP, f)) {
        drain_rest_of_line(f, line);
        if (!parse_excerpt_jsonl_line(line, &parsed)) continue;
        if (filter_book_crc32 != 0 && parsed.book_crc32 != filter_book_crc32) continue;
        if (count < max_count) {
            out_list[count++] = parsed;
        } else {
            memmove(&out_list[0], &out_list[1], (size_t)(max_count - 1) * sizeof(pp_excerpt_t));
            out_list[max_count - 1] = parsed;
        }
    }
    hal_psram_free(line);
    fclose(f);

    for (int i = 0; i < count / 2; ++i) {
        pp_excerpt_t tmp = out_list[i];
        out_list[i] = out_list[count - 1 - i];
        out_list[count - 1 - i] = tmp;
    }
    return count;
}

bool pp_store_delete_excerpt(const char *excerpt_id) {
    if (!excerpt_id || !excerpt_id[0]) return false;
    char rd_dir[PP_MAX_PATH], exc_path[PP_MAX_PATH], tmp_path[PP_MAX_PATH + 8];
    active_data_root(rd_dir, sizeof(rd_dir));
    snprintf(exc_path, sizeof(exc_path), "%s/excerpts.jsonl", rd_dir);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", exc_path);

    FILE *fr = fopen_or_recover_tmp(exc_path);
    if (!fr) return false;
    char *line = (char *)hal_psram_alloc(PP_EXCERPT_LINE_BUF_CAP);
    if (!line) { fclose(fr); return false; }
    FILE *fw = fopen(tmp_path, "wb");
    if (!fw) { hal_psram_free(line); fclose(fr); return false; }

    bool removed = false;
    bool wr_ok   = true;
    while (fgets(line, (int)PP_EXCERPT_LINE_BUF_CAP, fr)) {
        size_t l = strlen(line);
        bool has_nl = (l > 0 && line[l - 1] == '\n');
        char rec_id[24] = { 0 };
        find_json_str(line, "id", rec_id, sizeof(rec_id));
        if (rec_id[0] && strcmp(rec_id, excerpt_id) == 0) {
            removed = true;
            if (!has_nl) drain_rest_of_line(fr, line);
            continue;
        }
        if (fputs(line, fw) == EOF) { wr_ok = false; break; }
        // 超长非目标行完整逐块拷贝，绝不把半截残行写回文件。
        // Copy any continuation chunks of an overlong non-target line intact.
        while (!has_nl && fgets(line, (int)PP_EXCERPT_LINE_BUF_CAP, fr)) {
            l = strlen(line);
            has_nl = (l > 0 && line[l - 1] == '\n');
            if (fputs(line, fw) == EOF) { wr_ok = false; break; }
        }
        if (!wr_ok) break;
    }
    hal_psram_free(line);
    fclose(fr);
    if (!removed || !wr_ok) {
        (void)fclose(fw);
        (void)remove(tmp_path);
        return false;
    }
    return finish_atomic_file(fw, tmp_path, exc_path, true);
}

bool pp_store_append_clipping(const char *book_title, const char *chapter_name,
                              uint8_t progress_pct, const char *body_utf8,
                              const hal_pmu_status_t *pmu_opt) {
    if (!body_utf8 || !body_utf8[0]) return false;
    pp_excerpt_t ex;
    memset(&ex, 0, sizeof(ex));
    if (book_title) strncpy(ex.title, book_title, sizeof(ex.title) - 1);
    if (chapter_name) strncpy(ex.chapter, chapter_name, sizeof(ex.chapter) - 1);
    ex.progress_pct = progress_pct;
    strncpy(ex.text, body_utf8, sizeof(ex.text) - 1);
    return pp_store_save_excerpt(&ex, pmu_opt);
}

/* ---- 确定性极简中式线装书封合成器 (.cov) / Minimalist Thread-Bound Cover Generator ---- */

static void draw_vertical_cjk_column(pp_canvas_t *c, int cx, int top_y, int max_h,
                                     uint8_t fsize, const char *title_utf8) {
    const char *p = title_utf8;
    int cur_y = top_y;
    int count = 0;
    while (*p && count < 6 && cur_y + fsize <= top_y + max_h) {
        uint32_t cp = pp_utf8_next(&p);
        if (!cp || cp == '.' || cp == '(' || cp == 0xFF08U) break;
        pp_glyph_t g;
        if (pp_font_get_glyph(PP_FONT_ROLE_UI_FIXED, fsize, 1, 1, cp, &g) && g.bitmap_4bpp) {
            int gx = cx - g.width / 2;
            int gy = cur_y + (fsize - g.height) / 2;
            int stride = (g.width + 1) / 2;
            for (int ry = 0; ry < g.height; ++ry) {
                for (int rx = 0; rx < g.width; ++rx) {
                    uint8_t b = g.bitmap_4bpp[ry * stride + (rx >> 1)];
                    uint8_t g4 = (rx & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
                    if (g4 < PP_GRAY_WHITE) pp_canvas_set_pixel(c, gx + rx, gy + ry, g4);
                }
            }
        }
        cur_y += fsize + 3;
        count++;
    }
}

bool pp_store_get_or_build_mini_cover(uint32_t book_crc32, const char *clean_title,
                                      const char *format_tag, uint8_t out_4bpp[PP_COVER_THUMB_BYTES]) {
    if (!out_4bpp) return false;

    char cov_path[PP_MAX_PATH] = { 0 };
    if (hal_storage_is_mounted() && book_crc32 != 0) {
        pp_store_ensure_sd_dirs();
        snprintf(cov_path, sizeof(cov_path), "%s/.picopure/covers/%08x.cov",
                 hal_sdcard_root(), (unsigned)book_crc32);
        FILE *f = fopen(cov_path, "rb");
        if (f) {
            size_t got = fread(out_4bpp, 1, PP_COVER_THUMB_BYTES, f);
            fclose(f);
            if (got == PP_COVER_THUMB_BYTES) return true;
        }
    }

    memset(out_4bpp, 0xFF, PP_COVER_THUMB_BYTES);
    pp_canvas_t sub = {
        .fb          = out_4bpp,
        .width       = PP_COVER_THUMB_W,
        .height      = PP_COVER_THUMB_H,
        .stride      = (PP_COVER_THUMB_W + 1) / 2,
        .track_dirty = false,
    };

    pp_canvas_fill_rect(&sub, 0, 0, PP_COVER_THUMB_W, PP_COVER_THUMB_H, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(&sub, 0, 0, PP_COVER_THUMB_W, PP_COVER_THUMB_H, 2, PP_GRAY_BLACK);
    pp_canvas_stroke_rect(&sub, 4, 4, PP_COVER_THUMB_W - 8, PP_COVER_THUMB_H - 8, 1, PP_GRAY_DARK);

    const uint32_t style = book_crc32 % 3U;
    const char *title = (clean_title && clean_title[0]) ? clean_title : "墨简藏书";

    if (style == 0) {
        pp_canvas_fill_rect(&sub, 58, 12, 26, 98, PP_GRAY_WHITE);
        pp_canvas_stroke_rect(&sub, 58, 12, 26, 98, 1, PP_GRAY_BLACK);
        draw_vertical_cjk_column(&sub, 71, 18, 86, 18, title);
    } else if (style == 1) {
        pp_canvas_fill_rect(&sub, 14, 14, PP_COVER_THUMB_W - 28, PP_COVER_THUMB_H - 28, PP_GRAY_WHITE);
        pp_canvas_stroke_rect(&sub, 14, 14, PP_COVER_THUMB_W - 28, PP_COVER_THUMB_H - 28, 1, PP_GRAY_BLACK);
        draw_vertical_cjk_column(&sub, PP_COVER_THUMB_W / 2, 22, 84, 18, title);
    } else {
        pp_canvas_vline(&sub, 18, 4, PP_COVER_THUMB_H - 8, PP_GRAY_BLACK);
        for (int k = 0; k < 4; ++k) {
            int ky = 22 + k * 28;
            pp_canvas_hline(&sub, 4, ky, 14, PP_GRAY_BLACK);
            pp_canvas_fill_rect(&sub, 16, ky - 1, 4, 3, PP_GRAY_BLACK);
        }
        pp_canvas_fill_rect(&sub, 54, 14, 28, 96, PP_GRAY_WHITE);
        pp_canvas_stroke_rect(&sub, 54, 14, 28, 96, 1, PP_GRAY_BLACK);
        draw_vertical_cjk_column(&sub, 68, 20, 84, 18, title);
    }
    (void)format_tag;

    if (cov_path[0]) {
        FILE *fw = fopen(cov_path, "wb");
        if (fw) {
            (void)fwrite(out_4bpp, 1, PP_COVER_THUMB_BYTES, fw);
            fclose(fw);
        }
    }
    return true;
}

void pp_store_draw_fullscreen_cover(pp_canvas_t *c, uint32_t book_crc32,
                                    const char *clean_title, const char *badge_str,
                                    uint8_t progress_pct) {
    if (!c) return;
    pp_canvas_clear(c);

    const int pad_x = c->width / 7;
    const int pad_y = c->height / 8;
    const int box_w = c->width - pad_x * 2;
    const int box_h = c->height - pad_y * 2;

    pp_canvas_fill_rect(c, pad_x, pad_y, box_w, box_h, PP_GRAY_PAPER_TINT);
    pp_canvas_stroke_rect(c, pad_x, pad_y, box_w, box_h, 3, PP_GRAY_BLACK);
    pp_canvas_stroke_rect(c, pad_x + 10, pad_y + 10, box_w - 20, box_h - 20, 1, PP_GRAY_DARK);

    const int spine_x = pad_x + 48;
    pp_canvas_vline(c, spine_x, pad_y + 10, box_h - 20, PP_GRAY_DARK);
    for (int k = 0; k < 4; ++k) {
        int ky = pad_y + box_h / 5 + k * (box_h / 5);
        pp_canvas_fill_rect(c, pad_x + 10, ky, 38, 2, PP_GRAY_BLACK);
    }

    const int slip_w = 112;
    const int slip_h = (box_h * 3) / 5;
    const int slip_x = pad_x + box_w - slip_w - 44;
    const int slip_y = pad_y + 48;
    pp_canvas_fill_rect(c, slip_x, slip_y, slip_w, slip_h, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, slip_x, slip_y, slip_w, slip_h, 2, PP_GRAY_BLACK);
    pp_canvas_stroke_rect(c, slip_x + 5, slip_y + 5, slip_w - 10, slip_h - 10, 1, PP_GRAY_DARK);

    draw_vertical_cjk_column(c, slip_x + slip_w / 2, slip_y + 24, slip_h - 48, 42,
                             clean_title && clean_title[0] ? clean_title : "墨简静读");

    char meta[96];
    snprintf(meta, sizeof(meta), "[%s] · 已读 %u%%",
             badge_str && badge_str[0] ? badge_str : "藏书", (unsigned)progress_pct);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                      spine_x + 24, pad_y + box_h - 60, box_w - 100, meta);
    (void)book_crc32;
}

/* ---- 26 周（182 天）5 阶灰阶墨水屏阅读热力图绘制 ---- */

void pp_store_draw_heatmap_box(pp_canvas_t *c, int x, int y, int w, int h,
                               const pp_stats_overview_t *stats) {
    if (!c || !stats || w < 120 || h < 80) return;

    pp_canvas_fill_rect(c, x, y, w, h, PP_GRAY_WHITE);
    pp_canvas_stroke_rect(c, x, y, w, h, 1, PP_GRAY_BLACK);

    const int pad = 14;
    const int legend_h = 38;
    const int grid_w = w - pad * 2;
    const int grid_h = h - pad * 2 - legend_h;
    const int gap = 3;
    int cell_w = (grid_w - (PP_HEATMAP_WEEKS - 1) * gap) / PP_HEATMAP_WEEKS;
    int cell_h = (grid_h - 6 * gap) / 7;
    int cell = cell_w < cell_h ? cell_w : cell_h;
    if (cell < 6) cell = 6;

    int actual_w = PP_HEATMAP_WEEKS * cell + (PP_HEATMAP_WEEKS - 1) * gap;
    int actual_h = 7 * cell + 6 * gap;
    int gx0 = x + (w - actual_w) / 2;
    int gy0 = y + pad + (grid_h - actual_h) / 2;

    static const uint8_t k_fills[5] = {
        PP_GRAY_WHITE, PP_GRAY_LIGHT, PP_GRAY_MID, PP_GRAY_DARK, PP_GRAY_BLACK
    };

    for (int wk = 0; wk < PP_HEATMAP_WEEKS; ++wk) {
        for (int dy = 0; dy < 7; ++dy) {
            int idx = wk * 7 + dy;
            uint8_t lv = stats->heatmap[idx] <= 4 ? stats->heatmap[idx] : 4;
            int cx = gx0 + wk * (cell + gap);
            int cy = gy0 + dy * (cell + gap);
            if (lv == 0) {
                pp_canvas_fill_rect(c, cx, cy, cell, cell, PP_GRAY_PAPER_TINT);
                pp_canvas_stroke_rect(c, cx, cy, cell, cell, 1, PP_GRAY_LIGHT);
            } else {
                pp_canvas_fill_rect(c, cx, cy, cell, cell, k_fills[lv]);
            }
        }
    }

    int ly = y + h - legend_h + 6;
    int right_legend_w = 5 * 20 + 76;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      gx0, ly, w - pad * 2 - right_legend_w - 8, "近 26 周阅读热力 (ORD-1)");

    int lx = x + w - pad - right_legend_w;
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      lx, ly, 36, "少");
    lx += 30;
    for (int lv = 0; lv < 5; ++lv) {
        if (lv == 0) {
            pp_canvas_fill_rect(c, lx, ly + 4, 16, 16, PP_GRAY_PAPER_TINT);
            pp_canvas_stroke_rect(c, lx, ly + 4, 16, 16, 1, PP_GRAY_LIGHT);
        } else {
            pp_canvas_fill_rect(c, lx, ly + 4, 16, 16, k_fills[lv]);
        }
        lx += 20;
    }
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      lx + 4, ly, 36, "多");
}

void pp_store_draw_fullscreen_heatmap(pp_canvas_t *c, const pp_stats_overview_t *stats,
                                      const char *active_book_title) {
    if (!c || !stats) return;
    pp_canvas_clear(c);

    const int mx = 32, my = 44;
    const int bw = c->width - mx * 2;
    const int bh = c->height - my * 2;
    pp_canvas_stroke_rect(c, mx, my, bw, bh, 2, PP_GRAY_BLACK);

    const char *hdr = "墨简 · 阅读时光与 26 周热力图";
    int hw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, hdr);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_LG, 1, 2, PP_GRAY_BLACK,
                      (c->width - (hw < bw - 48 ? hw : bw - 48)) / 2, my + 24, bw - 48, hdr);
    pp_canvas_hline(c, mx + 24, my + 80, bw - 48, PP_GRAY_LIGHT);

    char stat_line[160];
    snprintf(stat_line, sizeof(stat_line),
             "累计 %u 小时 %u 分 · 连续 %u 天 · 活跃 %u 天 · 摘录 %u 条",
             (unsigned)(stats->total_read_sec / 3600U),
             (unsigned)((stats->total_read_sec % 3600U) / 60U),
             (unsigned)stats->current_streak,
             (unsigned)stats->active_days,
             (unsigned)stats->total_excerpts);
    int sw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, stat_line);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_BLACK,
                      (c->width - (sw < bw - 48 ? sw : bw - 48)) / 2, my + 102, bw - 48, stat_line);

    int hbox_h = (c->height < 800) ? 236 : 320;
    pp_store_draw_heatmap_box(c, mx + 24, my + 150, bw - 48, hbox_h, stats);

    if (active_book_title && active_book_title[0]) {
        char bk[160];
        snprintf(bk, sizeof(bk), "正在品读：《%s》", active_book_title);
        int kw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, bk);
        pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_MD, 1, 2, PP_GRAY_BLACK,
                          (c->width - (kw < bw - 48 ? kw : bw - 48)) / 2, my + 178 + hbox_h, bw - 48, bk);
    }

    const char *foot = "已休眠 · 短按右侧电源键继续阅读";
    int fw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, foot);
    pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_FOOTER, 0, 2, PP_GRAY_DARK,
                      (c->width - (fw < bw - 48 ? fw : bw - 48)) / 2, my + bh - 48, bw - 48, foot);
}

/* ---- 4bpp 预渲染锁屏缓存与书籍收藏持久化 / 4bpp Lockscreen Cache & Favorites Store ---- */

#define PP_LOCK_CACHE_MAGIC   0x50504C43U // "PPLC"
#define PP_LOCK_CACHE_VERSION 1U

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint16_t width;
    uint16_t height;
    uint8_t  style;
    uint8_t  reserved[3];
    uint32_t key_hash;
    uint32_t payload_bytes;
} lock_cache_hdr_t;

bool pp_store_lock_cache_load(uint8_t *dst_fb, uint16_t width, uint16_t height,
                              uint8_t style, uint32_t key_hash) {
    if (!dst_fb || !hal_storage_is_mounted()) return false;
    const size_t expected = (size_t)((width + 1U) / 2U) * (size_t)height;
    if (expected == 0 || expected > EPD_FB_SIZE_BYTES) return false;

    char path[PP_MAX_PATH];
    snprintf(path, sizeof(path), "%s/.picopure/cache/lock_cache.raw", hal_sdcard_root());
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    lock_cache_hdr_t hdr;
    bool ok = false;
    if (fread(&hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
        hdr.magic == PP_LOCK_CACHE_MAGIC &&
        hdr.version == PP_LOCK_CACHE_VERSION &&
        hdr.width == width &&
        hdr.height == height &&
        hdr.style == style &&
        hdr.key_hash == key_hash &&
        hdr.payload_bytes == (uint32_t)expected) {
        ok = (fread(dst_fb, 1, expected, f) == expected);
    }
    fclose(f);
    return ok;
}

bool pp_store_lock_cache_save(const uint8_t *src_fb, uint16_t width, uint16_t height,
                              uint8_t style, uint32_t key_hash) {
    if (!src_fb || !hal_storage_is_mounted()) return false;
    const size_t expected = (size_t)((width + 1U) / 2U) * (size_t)height;
    if (expected == 0 || expected > EPD_FB_SIZE_BYTES) return false;

    pp_store_ensure_sd_dirs();
    char path[PP_MAX_PATH], tmp[PP_MAX_PATH + 8];
    snprintf(path, sizeof(path), "%s/.picopure/cache/lock_cache.raw", hal_sdcard_root());
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *f = fopen(tmp, "wb");
    if (!f) return false;

    lock_cache_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic         = PP_LOCK_CACHE_MAGIC;
    hdr.version       = PP_LOCK_CACHE_VERSION;
    hdr.width         = width;
    hdr.height        = height;
    hdr.style         = style;
    hdr.key_hash      = key_hash;
    hdr.payload_bytes = (uint32_t)expected;

    bool ok = (fwrite(&hdr, 1, sizeof(hdr), f) == sizeof(hdr)) &&
              (fwrite(src_fb, 1, expected, f) == expected);
    return finish_atomic_file(f, tmp, path, ok);
}

static int purge_dir_files(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    int removed = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char full[PP_MAX_PATH + 64];
        snprintf(full, sizeof(full), "%s/%s", dir_path, e->d_name);
        if (remove(full) == 0) removed++;
    }
    closedir(d);
    return removed;
}

int pp_store_clear_visual_caches(void) {
    if (!hal_storage_is_mounted()) return 0;
    char dir_p[PP_MAX_PATH];
    int total = 0;
    snprintf(dir_p, sizeof(dir_p), "%s/.picopure/cache", hal_sdcard_root());
    total += purge_dir_files(dir_p);
    snprintf(dir_p, sizeof(dir_p), "%s/.picopure/covers", hal_sdcard_root());
    total += purge_dir_files(dir_p);
    return total;
}

static int read_favorites_file(const char *path, uint32_t *out_crcs, int max_count) {
    FILE *f = fopen_or_recover_tmp(path);
    if (!f) return -1;
    int cnt = 0;
    char line[64];
    while (cnt < max_count && fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\r' || line[0] == '\n') continue;
        unsigned long v = strtoul(line, NULL, 16);
        if (v == 0UL) continue;
        uint32_t crc = (uint32_t)v;
        bool dup = false;
        for (int i = 0; i < cnt; ++i) {
            if (out_crcs[i] == crc) { dup = true; break; }
        }
        if (!dup) out_crcs[cnt++] = crc;
    }
    fclose(f);
    return cnt;
}

static bool write_favorites_file(const char *path, const uint32_t *crcs, int count) {
    char tmp[PP_MAX_PATH + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = (fprintf(f, "# PicoPure Favorites (ORD-1 book_id hex list)\n") >= 0);
    for (int i = 0; ok && i < count; ++i) {
        if (crcs[i] != 0U && fprintf(f, "%08x\n", (unsigned)crcs[i]) < 0) {
            ok = false;
        }
    }
    return finish_atomic_file(f, tmp, path, ok);
}

int pp_store_load_favorites(uint32_t *out_crcs, int max_count) {
    if (!out_crcs || max_count <= 0) return 0;
    char path[PP_MAX_PATH];
    if (hal_storage_is_mounted()) {
        snprintf(path, sizeof(path), "%s/ReadingData/favorites.txt", hal_sdcard_root());
        int n = read_favorites_file(path, out_crcs, max_count);
        if (n >= 0) return n;
    }
    snprintf(path, sizeof(path), "%s/favorites.txt", hal_state_root());
    int n = read_favorites_file(path, out_crcs, max_count);
    return n > 0 ? n : 0;
}

bool pp_store_is_favorite(uint32_t book_crc32) {
    if (book_crc32 == 0U) return false;
    uint32_t list[PP_MAX_BOOK_RECORDS];
    int n = pp_store_load_favorites(list, PP_MAX_BOOK_RECORDS);
    for (int i = 0; i < n; ++i) {
        if (list[i] == book_crc32) return true;
    }
    return false;
}

bool pp_store_toggle_favorite(uint32_t book_crc32) {
    if (book_crc32 == 0U) return false;
    uint32_t list[PP_MAX_BOOK_RECORDS];
    int n = pp_store_load_favorites(list, PP_MAX_BOOK_RECORDS);
    int found = -1;
    for (int i = 0; i < n; ++i) {
        if (list[i] == book_crc32) { found = i; break; }
    }
    bool now_fav = false;
    if (found >= 0) {
        for (int i = found; i + 1 < n; ++i) list[i] = list[i + 1];
        n--;
        now_fav = false;
    } else if (n < PP_MAX_BOOK_RECORDS) {
        list[n++] = book_crc32;
        now_fav = true;
    }

    char path[PP_MAX_PATH];
    make_dir_if_missing(hal_state_root());
    snprintf(path, sizeof(path), "%s/favorites.txt", hal_state_root());
    (void)write_favorites_file(path, list, n);
    if (hal_storage_is_mounted()) {
        pp_store_ensure_sd_dirs();
        snprintf(path, sizeof(path), "%s/ReadingData/favorites.txt", hal_sdcard_root());
        (void)write_favorites_file(path, list, n);
    }
    return now_fav;
}
