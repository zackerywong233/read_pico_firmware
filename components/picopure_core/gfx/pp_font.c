/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：字体光栅化、.ttf/.otf/.ttc 中文名称流式提取、大字库常驻表切片加载与 2MB LRU 字形池实现。
 *
 * English: Implementation of font rasterization, fseek-based .ttf/.otf/.ttc Chinese
 * name parsing, resident-table streamed glyph loading for multi-megabyte CJK fonts,
 * 4-level synthetic bold, 4-level Gamma/binary contrast, and 2MB 4bpp LRU glyph cache.
 *
 * 冻结：合成加粗严格保持 advance_x 不变；三级回退链保底永不出现乱码崩溃。
 * Frozen: Synthetic bold strictly preserves advance_x; 3-tier fallback prevents missing-glyph crashes.
 */

#include "pp_font.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

// 将 stb_truetype 光栅化临时顶点/边表分配接管到带 512KB 上限的 PSRAM 池，防止畸形字形耗尽片上 SRAM。
// Route stb_truetype scratch allocations through a 512KB-capped PSRAM wrapper to protect internal SRAM.
#define PP_STBTT_HEAP_LIMIT (512U * 1024U)
static size_t s_stbtt_used = 0;

typedef union {
    size_t      sz;
    max_align_t align;
} stbtt_hdr_t;

static void *pp_stbtt_malloc(size_t n, void *user) {
    (void)user;
    if (s_stbtt_used + sizeof(stbtt_hdr_t) >= PP_STBTT_HEAP_LIMIT ||
        n > PP_STBTT_HEAP_LIMIT - s_stbtt_used - sizeof(stbtt_hdr_t)) {
        return NULL;
    }
    stbtt_hdr_t *h = (stbtt_hdr_t *)hal_psram_alloc(sizeof(stbtt_hdr_t) + n);
    if (!h) return NULL;
    h->sz = n;
    s_stbtt_used += n + sizeof(stbtt_hdr_t);
    return (void *)(h + 1);
}

static void pp_stbtt_free(void *p, void *user) {
    (void)user;
    if (!p) return;
    stbtt_hdr_t *h = ((stbtt_hdr_t *)p) - 1;
    if (s_stbtt_used >= h->sz + sizeof(stbtt_hdr_t)) {
        s_stbtt_used -= h->sz + sizeof(stbtt_hdr_t);
    } else {
        s_stbtt_used = 0;
    }
    hal_psram_free(h);
}

#define STBTT_malloc(x, u) pp_stbtt_malloc((x), (u))
#define STBTT_free(x, u)   pp_stbtt_free((x), (u))
#define STB_TRUETYPE_IMPLEMENTATION
#include "../vendor/stb_truetype.h"

static void copy_cstr(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* ---- UTF-8 辅助解码 / UTF-8 Decoder ---- */

uint32_t pp_utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)(*p);
    if (!s || !*s) return 0;
    if (s[0] < 0x80U) {
        *p = (const char *)(s + 1);
        return s[0];
    }
    if ((s[0] & 0xE0U) == 0xC0U && (s[1] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1FU) << 6) | (uint32_t)(s[1] & 0x3FU);
        *p = (const char *)(s + 2);
        return cp >= 0x80U ? cp : 0xFFFDU;
    }
    if ((s[0] & 0xF0U) == 0xE0U && (s[1] & 0xC0U) == 0x80U && (s[2] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0FU) << 12) |
                      ((uint32_t)(s[1] & 0x3FU) << 6) |
                      (uint32_t)(s[2] & 0x3FU);
        *p = (const char *)(s + 3);
        return (cp >= 0x800U && (cp < 0xD800U || cp > 0xDFFFU)) ? cp : 0xFFFDU;
    }
    if ((s[0] & 0xF8U) == 0xF0U && (s[1] & 0xC0U) == 0x80U &&
        (s[2] & 0xC0U) == 0x80U && (s[3] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(s[0] & 0x07U) << 18) |
                      ((uint32_t)(s[1] & 0x3FU) << 12) |
                      ((uint32_t)(s[2] & 0x3FU) << 6) |
                      (uint32_t)(s[3] & 0x3FU);
        *p = (const char *)(s + 4);
        return (cp >= 0x10000U && cp <= 0x10FFFFU) ? cp : 0xFFFDU;
    }
    *p = (const char *)(s + 1);
    return 0xFFFDU;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* ---- 字体槽句柄：支持整包驻留与超大字库常驻表+单字流式切片双模式 ---- */
/* ---- Font Slot Handle: Full-in-RAM or Resident-Tables + Streamed-Glyf ---- */

#define GLYF_SCRATCH_CAP (32U * 1024U)

typedef struct {
    bool           ready;
    bool           streamed_glyf;      ///< true: 超大 TTF/TTC 按需流式读 glyf / streamed glyf mode
    FILE          *fp;                 ///< 大字体保持打开的文件流 / Open file for streamed mode
    char           file_path[PP_MAX_PATH]; ///< 流式字体文件路径（供休眠恢复与断流自愈重开） / Path for sleep resume & self-heal reopen
    uint8_t       *buf;                ///< 内存缓冲（内置自管或指向 font_stream_pool） / Font data buffer
    size_t         buf_len;
    bool           owns_buf;
    uint32_t       file_glyf_off;      ///< 原文件内 glyf 表起始偏移 / File offset of glyf table
    uint32_t       file_glyf_len;
    uint32_t       file_loca_off;
    uint32_t       file_loca_len;
    uint16_t       num_glyphs;
    uint16_t       index_to_loc_fmt;   ///< 0 = short (u16*2), 1 = long (u32)
    uint8_t       *orig_loca_copy;     ///< 常驻的原始 loca 表副本 / Resident original loca table
    uint32_t       synth_loca_off;     ///< 合成缓冲内可补丁 loca 偏移 / Patched loca offset in buf
    uint32_t       synth_glyf_off;     ///< 合成缓冲内 32KB 临时字形槽偏移 / Scratch glyf offset in buf
    int            ascent_raw;         ///< 缓存的字体原始上行高度 / Cached raw font ascent
    float          scale_per_px;       ///< 缓存的 1px 对应缩放因子 / Cached 1px scale factor
    stbtt_fontinfo info;
} pp_font_slot_t;

typedef enum {
    SLOT_BUILTIN  = 0,
    SLOT_PRIMARY  = 1,
    SLOT_BOLD     = 2,
    SLOT_FALLBACK = 3,
    SLOT_COUNT    = 4,
} slot_id_t;

static pp_font_slot_t s_slots[SLOT_COUNT];
static uint8_t       *s_stream_pool = NULL;
static size_t         s_stream_cap  = 0;
static bool           s_ui_follow   = false;

static pp_font_entry_t s_entries[PP_MAX_FONT_FACES];
static int             s_entry_count = 0;

/* ---- 双区乒乓 2-Way 组相联 4bpp 字形缓存与字宽缓存 / Dual-Bank 2-Way Glyph & Advance Cache ---- */

#define GLYPH_HASH_SETS    2048U
#define GLYPH_HASH_WAYS    2U
#define GLYPH_HASH_BUCKETS (GLYPH_HASH_SETS * GLYPH_HASH_WAYS)
#define ADV_CACHE_BUCKETS  2048U
#define RASTER_PLANE_BYTES (128U * 128U)

typedef struct {
    uint32_t codepoint;
    uint8_t  role_key;
    uint8_t  size_px;
    uint8_t  weight;
    uint8_t  contrast;
    int8_t   x_off;
    int8_t   y_off;
    uint8_t  width;
    uint8_t  height;
    uint8_t  advance_x;
    uint8_t  bank;
    uint32_t data_offset;
    uint32_t generation;
} glyph_cache_node_t;

typedef struct {
    uint32_t codepoint;
    uint8_t  role_key;
    uint8_t  size_px;
    uint8_t  advance_x;
    uint8_t  pad;
    uint32_t generation;
} adv_cache_node_t;

static glyph_cache_node_t *s_hash_nodes     = NULL;
static uint8_t            *s_pixel_pool     = NULL;
static size_t              s_pixel_cap      = 0;
static size_t              s_bank_cap       = 0;
static size_t              s_bank_used[2]   = { 0, 0 };
static uint32_t            s_bank_gen[2]    = { 1, 2 };
static uint8_t             s_active_bank    = 0;
static uint32_t            s_next_gen       = 3;
static adv_cache_node_t    s_adv_cache[ADV_CACHE_BUCKETS];
static uint32_t            s_adv_gen        = 1;
static uint8_t            *s_raster_scratch = NULL; ///< 常驻 PSRAM 的 32KB 光栅化双平面工作区（零栈占用） / Persistent 32KB PSRAM raster scratch
static uint8_t             s_gamma_lut[4][256];
static uint8_t             s_div15_lut[256];

static bool cache_slot_vmetrics(pp_font_slot_t *slot) {
    if (!slot) return false;
    int ascent = 0, descent = 0, line_gap = 0;
    stbtt_GetFontVMetrics(&slot->info, &ascent, &descent, &line_gap);
    if (ascent <= descent) return false;
    float sc = stbtt_ScaleForPixelHeight(&slot->info, 1.0f);
    if (!isfinite(sc) || sc <= 0.0f) return false;
    slot->ascent_raw   = ascent;
    slot->scale_per_px = sc;
    return true;
}

static void build_gamma_luts(void) {
    const double gammas[3] = { 1.00, 0.80, 0.62 };
    for (int m = 0; m < 3; ++m) {
        for (int a = 0; a < 256; ++a) {
            double norm = (double)a / 255.0;
            int ink = (int)lround(pow(norm, gammas[m]) * 15.0);
            if (ink < 0) ink = 0;
            if (ink > 15) ink = 15;
            s_gamma_lut[m][a] = (uint8_t)(15 - ink);
        }
    }
    for (int a = 0; a < 256; ++a) {
        // 档位 3：纯黑二值阈值，DU 极速黑白翻页零灰边残影。
        // Mode 3: crisp binary threshold for ghost-free DU page turns.
        s_gamma_lut[3][a] = (a >= 108) ? PP_GRAY_BLACK : PP_GRAY_WHITE;
    }
    for (int v = 0; v < 256; ++v) {
        int q = (v + 7) / 15;
        s_div15_lut[v] = (uint8_t)(q > 15 ? 15 : q);
    }
}

void pp_font_clear_glyph_cache(void) {
    s_bank_used[0] = 0;
    s_bank_used[1] = 0;
    s_active_bank  = 0;
    if (s_next_gen >= 0xFFFFFFFCU) {
        if (s_hash_nodes) memset(s_hash_nodes, 0, sizeof(glyph_cache_node_t) * GLYPH_HASH_BUCKETS);
        s_bank_gen[0] = 1;
        s_bank_gen[1] = 2;
        s_next_gen    = 3;
    } else {
        s_bank_gen[0] = s_next_gen++;
        s_bank_gen[1] = s_next_gen++;
    }
    s_adv_gen++;
    if (s_adv_gen == 0) {
        memset(s_adv_cache, 0, sizeof(s_adv_cache));
        s_adv_gen = 1;
    }
}

static void close_slot(pp_font_slot_t *s) {
    if (!s) return;
    if (s->fp) {
        fclose(s->fp);
        s->fp = NULL;
    }
    if (s->owns_buf && s->buf) {
        hal_psram_free(s->buf);
    }
    memset(s, 0, sizeof(*s));
}

/* ---- 解析 SFNT 表目录与构造超大 TTF 常驻表切片镜像 ---- */
/* ---- SFNT Table Directory Parser & Streamed Mini-TTF Builder ---- */

typedef struct {
    uint32_t offset;
    uint32_t length;
} sfnt_tbl_t;

static inline uint64_t align4_u64(uint32_t v) {
    return ((uint64_t)v + 3ULL) & ~3ULL;
}

static bool find_sfnt_tables(FILE *f, uint64_t fsize, uint8_t face_index, uint32_t *out_sfnt_off,
                             sfnt_tbl_t *head, sfnt_tbl_t *maxp, sfnt_tbl_t *hhea,
                             sfnt_tbl_t *cmap, sfnt_tbl_t *hmtx, sfnt_tbl_t *loca,
                             sfnt_tbl_t *glyf, sfnt_tbl_t *cff, sfnt_tbl_t *name_t) {
    if (fsize < 12ULL) return false;
    uint8_t hdr[12];
    if (fseek(f, 0, SEEK_SET) != 0 || fread(hdr, 1, 12, f) != 12) return false;
    uint32_t sfnt_off = 0;
    if (memcmp(hdr, "ttcf", 4) == 0) {
        uint32_t num_faces = be32(hdr + 8);
        if (face_index >= num_faces) return false;
        uint64_t off_pos = 12ULL + (uint64_t)face_index * 4ULL;
        if (off_pos + 4ULL > fsize) return false;
        uint8_t off_buf[4];
        if (fseek(f, (long)off_pos, SEEK_SET) != 0 ||
            fread(off_buf, 1, 4, f) != 4) return false;
        sfnt_off = be32(off_buf);
        if ((uint64_t)sfnt_off > fsize || fsize - (uint64_t)sfnt_off < 12ULL) return false;
        if (fseek(f, (long)sfnt_off, SEEK_SET) != 0 || fread(hdr, 1, 12, f) != 12) return false;
    } else if (face_index != 0) {
        return false;
    }

    uint32_t sfnt_ver = be32(hdr);
    if (sfnt_ver != 0x00010000U && memcmp(hdr, "OTTO", 4) != 0 && memcmp(hdr, "true", 4) != 0) {
        return false;
    }
    uint16_t num_tables = be16(hdr + 4);
    if (num_tables == 0 || num_tables > 128) return false;
    if ((uint64_t)sfnt_off + 12ULL + (uint64_t)num_tables * 16ULL > fsize) return false;

    if (out_sfnt_off) *out_sfnt_off = sfnt_off;
    sfnt_tbl_t zero = { 0, 0 };
    if (head) *head = zero;
    if (maxp) *maxp = zero;
    if (hhea) *hhea = zero;
    if (cmap) *cmap = zero;
    if (hmtx) *hmtx = zero;
    if (loca) *loca = zero;
    if (glyf) *glyf = zero;
    if (cff)  *cff  = zero;
    if (name_t) *name_t = zero;

    for (uint16_t i = 0; i < num_tables; ++i) {
        uint8_t rec[16];
        if (fread(rec, 1, 16, f) != 16) return false;
        sfnt_tbl_t t = { be32(rec + 8), be32(rec + 12) };
        // 严格校验表偏移与长度均在文件边界内，防 32 位整数回绕越界读。
        // Validate every table offset and length against file size to prevent 32-bit wraparound OOB reads.
        if ((uint64_t)t.offset > fsize || (uint64_t)t.length > fsize - (uint64_t)t.offset) {
            return false;
        }
        if (head && memcmp(rec, "head", 4) == 0) *head = t;
        else if (maxp && memcmp(rec, "maxp", 4) == 0) *maxp = t;
        else if (hhea && memcmp(rec, "hhea", 4) == 0) *hhea = t;
        else if (cmap && memcmp(rec, "cmap", 4) == 0) *cmap = t;
        else if (hmtx && memcmp(rec, "hmtx", 4) == 0) *hmtx = t;
        else if (loca && memcmp(rec, "loca", 4) == 0) *loca = t;
        else if (glyf && memcmp(rec, "glyf", 4) == 0) *glyf = t;
        else if (cff  && memcmp(rec, "CFF ", 4) == 0) *cff  = t;
        else if (name_t && memcmp(rec, "name", 4) == 0) *name_t = t;
    }
    return true;
}

static uint32_t orig_glyf_offset(const pp_font_slot_t *s, int glyph) {
    if (!s || !s->orig_loca_copy || glyph < 0 || glyph > (int)s->num_glyphs) return 0;
    if (s->index_to_loc_fmt == 0) {
        size_t off = (size_t)glyph * 2U;
        if (off + 2U > s->file_loca_len) return 0;
        return (uint32_t)be16(s->orig_loca_copy + off) * 2U;
    }
    size_t off = (size_t)glyph * 4U;
    if (off + 4U > s->file_loca_len) return 0;
    return be32(s->orig_loca_copy + off);
}

static void patch_synth_loca_entry(pp_font_slot_t *s, int glyph, uint32_t off, uint32_t len) {
    uint8_t *loca_p = s->buf + s->synth_loca_off;
    put_be32(loca_p + (size_t)glyph * 4U, off);
    put_be32(loca_p + (size_t)(glyph + 1) * 4U, off + len);
}

// 重新打开流式字体文件并在首次 I/O 前合法配置 8KB stdio 缓冲（严守 ISO C99 setvbuf 时序）。
// Reopen a streamed font FILE handle and attach an 8KB stdio buffer before any I/O (strict ISO C99).
static bool s_external_io_locked = false;

static bool reopen_streamed_slot_fp(pp_font_slot_t *s) {
    if (s_external_io_locked) return false;
    if (!s || !s->ready || !s->streamed_glyf || !s->file_path[0]) return false;
    if (s->fp) {
        fclose(s->fp);
        s->fp = NULL;
    }
    FILE *f = fopen(s->file_path, "rb");
    if (!f) return false;
    (void)setvbuf(f, NULL, _IOFBF, 8192);
    s->fp = f;
    return true;
}

// 将目标字形（及其复合字形组件）装载至互不相邻的合成槽位 (0, 2, 4...)，彻底避免相邻 loca 覆盖。
// Stage target glyph at synthetic slot 0 and any composite children at slots 2, 4, 6...
// 校验 TrueType 简单字形的轮廓头与指令长度，防止畸形 num_contours 令 stb_truetype 越界读。
// Validate TrueType simple glyph contour headers & instruction length so corrupt glyphs never trigger OOB reads.
static bool validate_simple_glyf_bounds(const uint8_t *dst, uint32_t glen) {
    if (!dst || glen < 10U) return false;
    int16_t num_contours = (int16_t)be16(dst);
    if (num_contours == 0) return true;
    if (num_contours < 0) return true; // 复合字形由调用方校验 / Composite validated by caller
    if (num_contours > 512) return false;
    uint32_t hdr_end = 10U + (uint32_t)num_contours * 2U + 2U;
    if (hdr_end > glen) return false;
    uint16_t prev_end = 0;
    for (int16_t i = 0; i < num_contours; ++i) {
        uint16_t cur_end = be16(dst + 10U + (uint32_t)i * 2U);
        if (i > 0 && cur_end < prev_end) return false;
        prev_end = cur_end;
    }
    if (prev_end >= 4096U) return false;
    uint16_t instr_len = be16(dst + 10U + (uint32_t)num_contours * 2U);
    if ((uint64_t)hdr_end + (uint64_t)instr_len > (uint64_t)glen) return false;
    return true;
}

    // (helper end)
static bool stage_streamed_glyph_into_slot(pp_font_slot_t *s, int orig_glyph, int synth_slot,
                                           int *io_next_child_slot, uint32_t *io_scratch_used, int depth) {
    if (!s || !s->streamed_glyf || depth > 5) return false;
    if (!s->fp && !reopen_streamed_slot_fp(s)) return false;
    if (orig_glyph < 0 || orig_glyph >= (int)s->num_glyphs) return false;
    if (synth_slot + 1 > (int)s->num_glyphs) return false;

    uint32_t g0 = orig_glyf_offset(s, orig_glyph);
    uint32_t g1 = orig_glyf_offset(s, orig_glyph + 1);
    if (g1 <= g0) {
        patch_synth_loca_entry(s, synth_slot, *io_scratch_used, 0);
        return true;
    }
    uint32_t glen = g1 - g0;
    // 禁止把不足 10 字节字形头的截断字形交给 stb_truetype 读脏 scratch。
    // Reject truncated non-empty glyphs shorter than the 10-byte TrueType glyph header.
    if (glen < 10U) {
        return false;
    }
    uint64_t aligned64 = align4_u64(glen);
    if ((uint64_t)*io_scratch_used + aligned64 > (uint64_t)GLYF_SCRATCH_CAP ||
        (uint64_t)g0 + (uint64_t)glen > (uint64_t)s->file_glyf_len) {
        return false;
    }
    uint32_t aligned = (uint32_t)aligned64;

    uint32_t dst_rel = *io_scratch_used;
    uint8_t *dst = s->buf + s->synth_glyf_off + dst_rel;
    const long glyph_file_pos = (long)((uint64_t)s->file_glyf_off + (uint64_t)g0);
    bool rd_ok = (fseek(s->fp, glyph_file_pos, SEEK_SET) == 0 &&
                  fread(dst, 1, glen, s->fp) == glen);
    if (!rd_ok) {
        // 遇 SD 卡重挂载/旧句柄失效或瞬态读错时自动重开句柄重试一次，杜绝整屏缺字。
        // Auto-reopen and retry once on stale post-sleep handles or transient SD read errors.
        if (!reopen_streamed_slot_fp(s) ||
            fseek(s->fp, glyph_file_pos, SEEK_SET) != 0 ||
            fread(dst, 1, glen, s->fp) != glen) {
            return false;
        }
    }
    *io_scratch_used += aligned;
    patch_synth_loca_entry(s, synth_slot, dst_rel, glen);

    int16_t num_contours = (int16_t)be16(dst);
    if (num_contours > 0) {
        if (!validate_simple_glyf_bounds(dst, glen)) {
            patch_synth_loca_entry(s, synth_slot, dst_rel, 0);
            return false;
        }
    } else if (num_contours < 0) {
        size_t pos = 10;
        uint16_t flags = 0x20U;
        while ((flags & 0x20U) != 0) {
            if (pos + 4U > glen) {
                // MORE_COMPONENTS 仍置位但数据已截断，直接失败防 stbtt__GetGlyphShapeTT 越界扫描。
                // Reject truncated composite glyphs with MORE_COMPONENTS set to prevent OOB scans.
                return false;
            }
            flags = be16(dst + pos);
            uint16_t sub_g = be16(dst + pos + 2);
            int child_slot = *io_next_child_slot;
            if (child_slot + 2 > (int)s->num_glyphs) {
                // 合成槽位不足时显式失败，绝不残留原始 sub_g 引发递归爆栈或读取脏槽位。
                // Fail explicitly when synthetic slots are exhausted instead of leaving raw sub_g.
                return false;
            }
            *io_next_child_slot += 2;
            put_be16(dst + pos + 2, (uint16_t)child_slot);
            if (!stage_streamed_glyph_into_slot(s, (int)sub_g, child_slot,
                                                io_next_child_slot, io_scratch_used, depth + 1)) {
                patch_synth_loca_entry(s, child_slot, 0, 0);
            }
            pos += 4U;
            if (flags & 0x01U) pos += 4U; else pos += 2U;
            if (flags & 0x08U) pos += 2U;
            else if (flags & 0x40U) pos += 4U;
            else if (flags & 0x80U) pos += 8U;
            if (pos > glen) {
                return false;
            }
        }
    }
    return true;
}

static bool load_slot_from_path(pp_font_slot_t *slot, const char *path, uint8_t face_index,
                                uint8_t *arena_slice, size_t arena_cap, bool own_alloc_if_small) {
    close_slot(slot);
    if (!path || !path[0]) return false;

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    // 严格在首次 fseek/fread 之前配置 8KB stdio 缓冲，遵循 ISO C99 规范并降低 FATFS 扇区读抖动。
    // Attach an 8KB stdio buffer strictly before any fseek/fread (ISO C99) to reduce FATFS sector churn.
    (void)setvbuf(f, NULL, _IOFBF, 8192);
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long fsize = ftell(f);
    if (fsize < 64) { fclose(f); return false; }

    // 在进入路径 A 或路径 B 之前先做 SFNT 表目录与最小表长/跨表一致性预检，杜绝畸形字体越界读或除零。
    // Pre-validate SFNT directory, minimum table sizes, and cross-table bounds before entering stb_truetype.
    sfnt_tbl_t head, maxp, hhea, cmap, hmtx, loca, glyf, cff;
    if (!find_sfnt_tables(f, (uint64_t)fsize, face_index, NULL,
                          &head, &maxp, &hhea, &cmap, &hmtx, &loca, &glyf, &cff, NULL) ||
        head.length < 54U || maxp.length < 6U || hhea.length < 36U || !cmap.length || !hmtx.length ||
        (cff.length == 0U && (glyf.length == 0U || loca.length == 0U))) {
        fclose(f);
        return false;
    }
    uint8_t head_raw[54] = { 0 }, maxp_raw[6] = { 0 }, hhea_raw[36] = { 0 };
    if (fseek(f, (long)head.offset, SEEK_SET) != 0 || fread(head_raw, 1, 54, f) != 54 ||
        fseek(f, (long)maxp.offset, SEEK_SET) != 0 || fread(maxp_raw, 1, 6, f) != 6 ||
        fseek(f, (long)hhea.offset, SEEK_SET) != 0 || fread(hhea_raw, 1, 36, f) != 36) {
        fclose(f);
        return false;
    }
    uint16_t num_glyphs   = be16(maxp_raw + 4);
    uint16_t loc_fmt      = be16(head_raw + 50);
    int16_t  hhea_ascent  = (int16_t)be16(hhea_raw + 4);
    int16_t  hhea_descent = (int16_t)be16(hhea_raw + 6);
    uint16_t num_hmetrics = be16(hhea_raw + 34);
    if (num_glyphs == 0U || hhea_ascent <= hhea_descent ||
        num_hmetrics == 0U || num_hmetrics > num_glyphs) {
        fclose(f);
        return false;
    }
    uint64_t need_hmtx = (uint64_t)num_hmetrics * 4ULL +
                         (uint64_t)(num_glyphs - num_hmetrics) * 2ULL;
    if ((uint64_t)hmtx.length < need_hmtx) {
        fclose(f);
        return false;
    }
    if (glyf.length > 0U && cff.length == 0U) {
        if (loc_fmt > 1U) {
            fclose(f);
            return false;
        }
        uint64_t need_loca = ((uint64_t)num_glyphs + 1ULL) * (loc_fmt ? 4ULL : 2ULL);
        if ((uint64_t)loca.length < need_loca) {
            fclose(f);
            return false;
        }
    }

    // 路径 A：中小型字库（如内置 1.1MB 子集字库）整包常驻内存，零文件 I/O。
    // Path A: Small/medium font fits completely in memory -> zero runtime file I/O.
    if (own_alloc_if_small && (size_t)fsize <= 1600U * 1024U) {
        uint8_t *mem = (uint8_t *)hal_psram_alloc((size_t)fsize);
        if (mem) {
            if (fseek(f, 0, SEEK_SET) == 0 && fread(mem, 1, (size_t)fsize, f) == (size_t)fsize) {
                int off = stbtt_GetFontOffsetForIndex(mem, face_index);
                if (off >= 0 && stbtt_InitFont(&slot->info, mem, off) && cache_slot_vmetrics(slot)) {
                    fclose(f);
                    slot->buf = mem;
                    slot->buf_len = (size_t)fsize;
                    slot->owns_buf = true;
                    slot->ready = true;
                    return true;
                }
            }
            hal_psram_free(mem);
        }
    } else if (arena_slice && (size_t)fsize <= arena_cap) {
        if (fseek(f, 0, SEEK_SET) == 0 && fread(arena_slice, 1, (size_t)fsize, f) == (size_t)fsize) {
            int off = stbtt_GetFontOffsetForIndex(arena_slice, face_index);
            if (off >= 0 && stbtt_InitFont(&slot->info, arena_slice, off) && cache_slot_vmetrics(slot)) {
                fclose(f);
                slot->buf = arena_slice;
                slot->buf_len = (size_t)fsize;
                slot->owns_buf = false;
                slot->ready = true;
                return true;
            }
        }
    }

    // 路径 B：10~35MB 大体积外置中文字体（TTF/TTC）：将 head/maxp/hhea/cmap/hmtx/loca 常驻 PSRAM，
    //         glyf 保持按需流式单字切片读取，彻底杜绝大字体爆内存！
    // Path B: Large 10-35MB CJK TTF/TTC -> keep core metric/cmap/loca tables resident in PSRAM
    //         and stream individual glyph outlines from SD on LRU cache miss.
    if (!arena_slice || arena_cap < 128U * 1024U) {
        fclose(f);
        return false;
    }

    // 若为 OpenType CFF 且核心表+CFF 能放入池中，则直接组装内存 SFNT。
    // If OpenType CFF fits inside arena_slice, pack tables + CFF into RAM directly.
    if (cff.length > 0 && glyf.length == 0) {
        const uint64_t total_need = 12ULL + 6ULL * 16ULL +
            align4_u64(head.length) + align4_u64(maxp.length) +
            align4_u64(hhea.length) + align4_u64(cmap.length) +
            align4_u64(hmtx.length) + align4_u64(cff.length);
        if (total_need <= (uint64_t)arena_cap && total_need <= (uint64_t)UINT32_MAX) {
            const char *tags[6] = { "CFF ", "cmap", "head", "hhea", "hmtx", "maxp" };
            sfnt_tbl_t srcs[6]  = { cff, cmap, head, hhea, hmtx, maxp };
            memcpy(arena_slice, "OTTO", 4);
            put_be16(arena_slice + 4, 6);
            put_be16(arena_slice + 6, 64);
            put_be16(arena_slice + 8, 2);
            put_be16(arena_slice + 10, 32);
            uint32_t cur = 12U + 6U * 16U;
            for (int i = 0; i < 6; ++i) {
                uint8_t *rec = arena_slice + 12 + i * 16;
                memcpy(rec, tags[i], 4);
                put_be32(rec + 4, 0);
                put_be32(rec + 8, cur);
                put_be32(rec + 12, srcs[i].length);
                if (fseek(f, (long)srcs[i].offset, SEEK_SET) != 0 ||
                    fread(arena_slice + cur, 1, srcs[i].length, f) != srcs[i].length) {
                    fclose(f);
                    return false;
                }
                cur += (uint32_t)align4_u64(srcs[i].length);
            }
            fclose(f);
            if (stbtt_InitFont(&slot->info, arena_slice, 0) && cache_slot_vmetrics(slot)) {
                slot->buf = arena_slice;
                slot->buf_len = cur;
                slot->ready = true;
                return true;
            }
            return false;
        }
        fclose(f);
        return false;
    }

    if (!loca.length || !glyf.length || loc_fmt > 1U) {
        fclose(f);
        return false;
    }
    uint64_t synth_loca_bytes64 = ((uint64_t)num_glyphs + 2ULL) * 4ULL;
    uint32_t synth_loca_bytes   = (uint32_t)synth_loca_bytes64;

    const uint64_t synth_sfnt_bytes64 = 12ULL + 7ULL * 16ULL +
        align4_u64(head.length) + align4_u64(maxp.length) +
        align4_u64(hhea.length) + align4_u64(cmap.length) +
        align4_u64(hmtx.length) + align4_u64(synth_loca_bytes) +
        (uint64_t)GLYF_SCRATCH_CAP;
    const uint64_t orig_loca_aligned64 = align4_u64(loca.length);

    if (synth_sfnt_bytes64 + orig_loca_aligned64 > (uint64_t)arena_cap ||
        synth_sfnt_bytes64 + orig_loca_aligned64 > (uint64_t)UINT32_MAX) {
        fclose(f);
        return false;
    }
    const size_t orig_loca_aligned = (size_t)orig_loca_aligned64;

    // 在合成 SFNT 中统一采用 32-bit long loca (indexToLocFormat = 1) 指向 32KB 临时槽。
    // Normalize the synthetic SFNT to 32-bit long loca pointing into the 32KB glyf scratch window.
    put_be32(arena_slice, 0x00010000U);
    put_be16(arena_slice + 4, 7);
    put_be16(arena_slice + 6, 64);
    put_be16(arena_slice + 8, 2);
    put_be16(arena_slice + 10, 48);

    uint32_t cur = 12U + 7U * 16U;
    const char *tags[5] = { "cmap", "head", "hhea", "hmtx", "maxp" };
    sfnt_tbl_t srcs[5]  = { cmap, head, hhea, hmtx, maxp };
    uint32_t head_pos_in_buf = 0;

    for (int i = 0; i < 5; ++i) {
        uint8_t *rec = arena_slice + 12 + i * 16;
        memcpy(rec, tags[i], 4);
        put_be32(rec + 4, 0);
        put_be32(rec + 8, cur);
        put_be32(rec + 12, srcs[i].length);
        if (fseek(f, (long)srcs[i].offset, SEEK_SET) != 0 ||
            fread(arena_slice + cur, 1, srcs[i].length, f) != srcs[i].length) {
            fclose(f);
            return false;
        }
        if (i == 1) head_pos_in_buf = cur;
        cur += (uint32_t)align4_u64(srcs[i].length);
    }
    put_be16(arena_slice + head_pos_in_buf + 50, 1); // Force long 32-bit loca format

    // Table 5: synthetic 32-bit loca
    uint8_t *rec_loca = arena_slice + 12 + 5 * 16;
    memcpy(rec_loca, "loca", 4);
    put_be32(rec_loca + 4, 0);
    put_be32(rec_loca + 8, cur);
    put_be32(rec_loca + 12, synth_loca_bytes);
    memset(arena_slice + cur, 0, (synth_loca_bytes + 3U) & ~3U);
    uint32_t synth_loca_off = cur;
    cur += (synth_loca_bytes + 3U) & ~3U;

    // Table 6: 32KB scratch glyf window
    uint8_t *rec_glyf = arena_slice + 12 + 6 * 16;
    memcpy(rec_glyf, "glyf", 4);
    put_be32(rec_glyf + 4, 0);
    put_be32(rec_glyf + 8, cur);
    put_be32(rec_glyf + 12, GLYF_SCRATCH_CAP);
    memset(arena_slice + cur, 0, GLYF_SCRATCH_CAP);
    uint32_t synth_glyf_off = cur;
    cur += GLYF_SCRATCH_CAP;

    // Append original loca table right after scratch glyf in PSRAM.
    uint8_t *orig_loca_ptr = arena_slice + cur;
    if (fseek(f, (long)loca.offset, SEEK_SET) != 0 ||
        fread(orig_loca_ptr, 1, loca.length, f) != loca.length) {
        fclose(f);
        return false;
    }

    if (!stbtt_InitFont(&slot->info, arena_slice, 0) || !cache_slot_vmetrics(slot)) {
        fclose(f);
        return false;
    }

    slot->ready          = true;
    slot->streamed_glyf  = true;
    slot->fp             = f;
    copy_cstr(slot->file_path, sizeof(slot->file_path), path);
    slot->buf            = arena_slice;
    slot->buf_len        = cur + orig_loca_aligned;
    slot->owns_buf       = false;
    slot->file_glyf_off  = glyf.offset;
    slot->file_glyf_len  = glyf.length;
    slot->file_loca_off  = loca.offset;
    slot->file_loca_len  = loca.length;
    slot->num_glyphs     = num_glyphs;
    slot->index_to_loc_fmt = loc_fmt;
    slot->orig_loca_copy = orig_loca_ptr;
    slot->synth_loca_off = synth_loca_off;
    slot->synth_glyf_off = synth_glyf_off;
    return true;
}

/* ---- 零内存膨胀读取 .ttf / .otf / .ttc 中文家族名 / Chinese Font Name Parser ---- */

static void utf16be_to_utf8(const uint8_t *src, size_t byte_len, char *dst, size_t dst_cap) {
    size_t out = 0;
    for (size_t i = 0; i + 1 < byte_len && out + 4 < dst_cap; i += 2) {
        uint32_t cp = be16(src + i);
        if (cp >= 0xD800U && cp <= 0xDBFFU && i + 3 < byte_len) {
            uint32_t lo = be16(src + i + 2);
            if (lo >= 0xDC00U && lo <= 0xDFFFU) {
                cp = 0x10000U + (((cp - 0xD800U) << 10) | (lo - 0xDC00U));
                i += 2;
            }
        }
        if (cp == 0) continue;
        if (cp < 0x80U) {
            dst[out++] = (char)cp;
        } else if (cp < 0x800U) {
            dst[out++] = (char)(0xC0U | (cp >> 6));
            dst[out++] = (char)(0x80U | (cp & 0x3FU));
        } else if (cp < 0x10000U) {
            dst[out++] = (char)(0xE0U | (cp >> 12));
            dst[out++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
            dst[out++] = (char)(0x80U | (cp & 0x3FU));
        } else {
            dst[out++] = (char)(0xF0U | (cp >> 18));
            dst[out++] = (char)(0x80U | ((cp >> 12) & 0x3FU));
            dst[out++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
            dst[out++] = (char)(0x80U | (cp & 0x3FU));
        }
    }
    dst[out] = '\0';
}

static void extract_face_names(FILE *f, uint8_t face_index, const char *fallback_stem,
                               char *out_display, size_t cap, bool *out_is_bold) {
    if (out_is_bold) *out_is_bold = false;
    copy_cstr(out_display, cap, fallback_stem);

    if (fseek(f, 0, SEEK_END) != 0) return;
    long fsize = ftell(f);
    if (fsize < 12) return;

    sfnt_tbl_t name_t;
    if (!find_sfnt_tables(f, (uint64_t)fsize, face_index, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &name_t) ||
        name_t.length < 6) {
        return;
    }

    uint8_t nhdr[6];
    if (fseek(f, (long)name_t.offset, SEEK_SET) != 0 || fread(nhdr, 1, 6, f) != 6) return;
    uint16_t count = be16(nhdr + 2);
    uint16_t str_off = be16(nhdr + 4);
    if (count > 256) count = 256;

    char fam_zh[64] = { 0 }, fam_en[64] = { 0 };
    char sub_zh[32] = { 0 }, sub_en[32] = { 0 };

    for (uint16_t i = 0; i < count; ++i) {
        uint8_t rec[12];
        if (fseek(f, (long)name_t.offset + 6L + (long)i * 12L, SEEK_SET) != 0 ||
            fread(rec, 1, 12, f) != 12) break;
        uint16_t pid  = be16(rec + 0);
        uint16_t eid  = be16(rec + 2);
        uint16_t lid  = be16(rec + 4);
        uint16_t nid  = be16(rec + 6);
        uint16_t slen = be16(rec + 8);
        uint16_t soff = be16(rec + 10);

        if (nid != 1 && nid != 2 && nid != 16 && nid != 17) continue;
        if (slen == 0 || slen > 128 || (uint32_t)str_off + soff + slen > name_t.length) continue;

        uint8_t raw[128];
        if (fseek(f, (long)name_t.offset + (long)str_off + (long)soff, SEEK_SET) != 0 ||
            fread(raw, 1, slen, f) != slen) continue;

        char decoded[96] = { 0 };
        if (pid == 3 && (eid == 1 || eid == 10)) {
            utf16be_to_utf8(raw, slen, decoded, sizeof(decoded));
        } else if (pid == 1 && eid == 0) {
            size_t n = slen < sizeof(decoded) - 1 ? slen : sizeof(decoded) - 1;
            memcpy(decoded, raw, n);
            decoded[n] = '\0';
        }
        if (!decoded[0]) continue;

        bool is_zh = (pid == 3 && (lid == 0x0804U || lid == 0x0404U || lid == 0x0C04U));
        if (nid == 16 || (nid == 1 && (!is_zh ? !fam_en[0] : !fam_zh[0]))) {
            if (is_zh) copy_cstr(fam_zh, sizeof(fam_zh), decoded);
            else if (!fam_en[0] || nid == 16) copy_cstr(fam_en, sizeof(fam_en), decoded);
        } else if (nid == 17 || nid == 2) {
            if (is_zh) copy_cstr(sub_zh, sizeof(sub_zh), decoded);
            else if (!sub_en[0] || nid == 17) copy_cstr(sub_en, sizeof(sub_en), decoded);
        }
    }

    const char *fam = fam_zh[0] ? fam_zh : (fam_en[0] ? fam_en : fallback_stem);
    const char *sub = sub_zh[0] ? sub_zh : sub_en;
    if (out_is_bold && sub_en[0]) {
        if (strstr(sub_en, "Bold") || strstr(sub_en, "bold") ||
            strstr(sub_en, "Semibold") || strstr(sub_en, "Heavy")) {
            *out_is_bold = true;
        }
    }
    if (sub[0] && strcasecmp(sub, "Regular") != 0 && strcmp(sub, "常规") != 0) {
        const size_t fam_len = strlen(fam);
        const size_t sub_len = strlen(sub);
        static const char separator[] = " · ";
        if (fam_len + sizeof(separator) - 1 + sub_len < cap) {
            memcpy(out_display, fam, fam_len);
            memcpy(out_display + fam_len, separator, sizeof(separator) - 1);
            memcpy(out_display + fam_len + sizeof(separator) - 1, sub, sub_len + 1);
        } else {
            copy_cstr(out_display, cap, fam);
        }
    } else {
        copy_cstr(out_display, cap, fam);
    }
}

/* ---- 公开初始化与字库管理接口 / Public Font Lifecycle & Scanner ---- */

bool pp_font_init(pp_psram_arenas_t *arenas) {
    if (!arenas) return false;
    build_gamma_luts();

    s_stream_pool = arenas->font_stream_pool;
    s_stream_cap  = arenas->font_stream_cap;

    const size_t hash_bytes = sizeof(glyph_cache_node_t) * GLYPH_HASH_BUCKETS;
    if (arenas->glyph_lru_pool && arenas->glyph_lru_cap > hash_bytes + 64U * 1024U) {
        s_hash_nodes = (glyph_cache_node_t *)arenas->glyph_lru_pool;
        memset(s_hash_nodes, 0, hash_bytes);
        s_pixel_pool = arenas->glyph_lru_pool + hash_bytes;
        s_pixel_cap  = arenas->glyph_lru_cap - hash_bytes;
        s_bank_cap   = (s_pixel_cap / 2U) & ~3U;
    } else {
        // 缓存池不足时显式清空旧指针，防止残留悬挂指针。
        // Explicitly clear cache pointers when glyph_lru_pool is unavailable to avoid dangling pointers.
        s_hash_nodes = NULL;
        s_pixel_pool = NULL;
        s_pixel_cap  = 0;
        s_bank_cap   = 0;
    }
    memset(s_adv_cache, 0, sizeof(s_adv_cache));
    s_external_io_locked = false;
    s_adv_gen      = 1;
    s_bank_used[0] = 0;
    s_bank_used[1] = 0;
    s_bank_gen[0]  = 1;
    s_bank_gen[1]  = 2;
    s_active_bank  = 0;
    s_next_gen     = 3;

    if (!s_raster_scratch) {
        s_raster_scratch = (uint8_t *)hal_psram_alloc(2U * RASTER_PLANE_BYTES);
        if (!s_raster_scratch) return false;
    }

    char builtin_path[PP_MAX_PATH];
    snprintf(builtin_path, sizeof(builtin_path), "%s/builtin_subset.ttf", hal_assets_root());
    if (!load_slot_from_path(&s_slots[SLOT_BUILTIN], builtin_path, 0, NULL, 0, true)) {
        hal_psram_free(s_raster_scratch);
        s_raster_scratch = NULL;
        return false;
    }

    s_entry_count = 1;
    memset(&s_entries[0], 0, sizeof(s_entries[0]));
    strncpy(s_entries[0].display_name, "内置圆体 (ChillDuan)", sizeof(s_entries[0].display_name) - 1);
    s_entries[0].is_builtin = true;
    return true;
}

void pp_font_shutdown(void) {
    s_external_io_locked = false;
    for (int i = 0; i < SLOT_COUNT; ++i) {
        close_slot(&s_slots[i]);
    }
    if (s_raster_scratch) {
        hal_psram_free(s_raster_scratch);
        s_raster_scratch = NULL;
    }
    // 清理池指针与容量，避免 Arena 释放后残留悬挂引用。
    // Clear pool pointers and capacities to avoid dangling references after arena release.
    s_stream_pool  = NULL;
    s_stream_cap   = 0;
    s_hash_nodes   = NULL;
    s_pixel_pool   = NULL;
    s_pixel_cap    = 0;
    s_bank_cap     = 0;
    s_bank_used[0] = 0;
    s_bank_used[1] = 0;
    s_entry_count  = 0;
}

void pp_font_reset_to_builtin(void) {
    s_external_io_locked = false;
    close_slot(&s_slots[SLOT_PRIMARY]);
    close_slot(&s_slots[SLOT_BOLD]);
    close_slot(&s_slots[SLOT_FALLBACK]);
    pp_font_clear_glyph_cache();
}

void pp_font_suspend_files(void) {
    // 浅睡前关闭外置流式字体 FILE 句柄（保留常驻表与惰性重开自愈能力）。
    // Close streamed external font FILE handles before sleep while preserving lazy self-heal reopen.
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if (s_slots[i].streamed_glyf && s_slots[i].fp) {
            fclose(s_slots[i].fp);
            s_slots[i].fp = NULL;
        }
    }
}

void pp_font_set_external_io_locked(bool locked) {
    // 无线传书/独占挂载期间锁定外置字库 I/O，严防 UI 渲染重开正在被覆盖/删除的 TF 卡字体文件。
    // Lock external font I/O during Wi-Fi transfer / exclusive mount so UI draws never reopen SD files.
    s_external_io_locked = locked;
    if (locked) {
        pp_font_suspend_files();
    }
}

void pp_font_resume_files(void) {
    s_external_io_locked = false;
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if (s_slots[i].ready && s_slots[i].streamed_glyf && !s_slots[i].fp) {
            (void)reopen_streamed_slot_fp(&s_slots[i]);
        }
    }
}

static bool has_font_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    return strcasecmp(dot, ".ttf") == 0 || strcasecmp(dot, ".otf") == 0 || strcasecmp(dot, ".ttc") == 0;
}

int pp_font_scan_directory(const char *fonts_dir) {
    s_entry_count = 1;
    memset(&s_entries[0], 0, sizeof(s_entries[0]));
    strncpy(s_entries[0].display_name, "内置圆体 (ChillDuan)", sizeof(s_entries[0].display_name) - 1);
    s_entries[0].is_builtin = true;

    if (!fonts_dir || !fonts_dir[0]) return s_entry_count;
    DIR *d = opendir(fonts_dir);
    if (!d) return s_entry_count;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s_entry_count < PP_MAX_FONT_FACES) {
        if (ent->d_name[0] == '.' || !has_font_ext(ent->d_name)) continue;
        if (strcasecmp(ent->d_name, "fallback.ttf") == 0 ||
            strcasecmp(ent->d_name, "fallback.otf") == 0) {
            continue;
        }
        char full[PP_MAX_PATH];
        const size_t dir_len = strlen(fonts_dir);
        const size_t name_len = strlen(ent->d_name);
        if (dir_len + 1 + name_len >= sizeof(full) || name_len >= sizeof(s_entries[0].file_name)) continue;
        memcpy(full, fonts_dir, dir_len);
        full[dir_len] = '/';
        memcpy(full + dir_len + 1, ent->d_name, name_len + 1);
        FILE *f = fopen(full, "rb");
        if (!f) continue;
        // 启用 8KB stdio 缓冲以减少解析多条 SFNT name 记录时的 FATFS 随机小读。
        // Attach an 8KB stdio buffer to avoid unbuffered FATFS random small reads while parsing SFNT name records.
        (void)setvbuf(f, NULL, _IOFBF, 8192);

        uint8_t hdr[12];
        uint32_t faces = 1;
        if (fread(hdr, 1, 12, f) == 12 && memcmp(hdr, "ttcf", 4) == 0) {
            faces = be32(hdr + 8);
            if (faces > 6) faces = 6;
        }

        char stem[PP_MAX_NAME];
        if (name_len >= sizeof(stem)) {
            fclose(f);
            continue;
        }
        memcpy(stem, ent->d_name, name_len + 1);
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';

        for (uint32_t fi = 0; fi < faces && s_entry_count < PP_MAX_FONT_FACES; ++fi) {
            pp_font_entry_t *dst = &s_entries[s_entry_count];
            memset(dst, 0, sizeof(*dst));
            copy_cstr(dst->file_name, sizeof(dst->file_name), ent->d_name);
            dst->face_index = (uint8_t)fi;
            extract_face_names(f, (uint8_t)fi, stem, dst->display_name,
                               sizeof(dst->display_name), &dst->is_bold_subfamily);
            s_entry_count++;
        }
        fclose(f);
    }
    closedir(d);
    return s_entry_count;
}

int pp_font_count(void) { return s_entry_count; }

const pp_font_entry_t *pp_font_get_entry(int index) {
    if (index < 0 || index >= s_entry_count) return &s_entries[0];
    return &s_entries[index];
}

bool pp_font_select_body(const char *fonts_dir, const char *file_name, uint8_t face_index) {
    s_external_io_locked = false;
    close_slot(&s_slots[SLOT_PRIMARY]);
    close_slot(&s_slots[SLOT_BOLD]);
    close_slot(&s_slots[SLOT_FALLBACK]);
    pp_font_clear_glyph_cache();

    if (!fonts_dir || !fonts_dir[0]) return true;

    // 先探测是否存在外置 fallback.ttf：无兜底字体时将整块 font_stream_pool 全额交给主字体。
    // Probe optional fallback.ttf first; when absent, dedicate 100% of font_stream_pool to primary font.
    char fb_path[PP_MAX_PATH];
    snprintf(fb_path, sizeof(fb_path), "%s/fallback.ttf", fonts_dir);
    bool has_fb = false;
    FILE *fb_chk = fopen(fb_path, "rb");
    if (fb_chk) {
        has_fb = true;
        fclose(fb_chk);
    }

    size_t prim_cap = has_fb ? ((s_stream_cap * 13U) / 20U) : s_stream_cap;
    size_t fb_cap   = s_stream_cap - prim_cap;

    bool primary_ok = true;
    if (file_name && file_name[0] && s_stream_pool) {
        char full[PP_MAX_PATH];
        snprintf(full, sizeof(full), "%s/%s", fonts_dir, file_name);
        primary_ok = load_slot_from_path(&s_slots[SLOT_PRIMARY], full, face_index,
                                         s_stream_pool, prim_cap, false);
    }

    // 探测可选外置全字集兜底字库 /sdcard/Fonts/fallback.ttf。
    // Load optional full-coverage CJK fallback font (/sdcard/Fonts/fallback.ttf) when present.
    if (has_fb && s_stream_pool && fb_cap >= 128U * 1024U) {
        (void)load_slot_from_path(&s_slots[SLOT_FALLBACK], fb_path, 0,
                                  s_stream_pool + prim_cap, fb_cap, false);
    }
    return primary_ok;
}

void pp_font_set_ui_follow(bool follow) {
    if (s_ui_follow != follow) {
        s_ui_follow = follow;
        pp_font_clear_glyph_cache();
    }
}

/* ---- 三级缺字无缝回退链解析 / 3-Tier Seamless Fallback Resolution ---- */

static slot_id_t resolve_slot_for_cp(pp_font_role_t role, uint32_t cp, int *out_glyph_idx) {
    if (role == PP_FONT_ROLE_UI_FIXED && !s_ui_follow) {
        const slot_id_t ui_chain[3] = { SLOT_BUILTIN, SLOT_FALLBACK, SLOT_PRIMARY };
        for (int i = 0; i < 3; ++i) {
            slot_id_t sid = ui_chain[i];
            if (!s_slots[sid].ready) continue;
            int g = stbtt_FindGlyphIndex(&s_slots[sid].info, (int)cp);
            if (g != 0) {
                if (out_glyph_idx) *out_glyph_idx = g;
                return sid;
            }
        }
        if (out_glyph_idx) *out_glyph_idx = 0;
        return SLOT_BUILTIN;
    }

    // 启用外置主字体时按 PRIMARY -> FALLBACK -> BUILTIN；否则优先 BUILTIN，防止 fallback.ttf 劫持内置字体与基线错配。
    // Resolve PRIMARY -> FALLBACK -> BUILTIN when external primary font is active, else BUILTIN -> FALLBACK.
    const slot_id_t chain_ext[3]     = { SLOT_PRIMARY, SLOT_FALLBACK, SLOT_BUILTIN };
    const slot_id_t chain_builtin[3] = { SLOT_BUILTIN, SLOT_FALLBACK, SLOT_PRIMARY };
    const slot_id_t *chain = s_slots[SLOT_PRIMARY].ready ? chain_ext : chain_builtin;
    for (int i = 0; i < 3; ++i) {
        slot_id_t sid = chain[i];
        if (!s_slots[sid].ready) continue;
        int g = stbtt_FindGlyphIndex(&s_slots[sid].info, (int)cp);
        if (g != 0) {
            if (out_glyph_idx) *out_glyph_idx = g;
            return sid;
        }
    }
    if (out_glyph_idx) *out_glyph_idx = 0;
    return SLOT_BUILTIN;
}

static inline uint8_t role_to_cache_key(pp_font_role_t role) {
    return (role == PP_FONT_ROLE_UI_FIXED && !s_ui_follow) ? 0U : 1U;
}

int pp_font_get_ascent(pp_font_role_t role, uint8_t font_size_px) {
    slot_id_t sid = (role == PP_FONT_ROLE_UI_FIXED && !s_ui_follow) ? SLOT_BUILTIN
        : (s_slots[SLOT_PRIMARY].ready ? SLOT_PRIMARY : SLOT_BUILTIN);
    if (!s_slots[sid].ready) return (font_size_px * 4) / 5;
    float scale = s_slots[sid].scale_per_px * (float)font_size_px;
    int px = (int)lroundf((float)s_slots[sid].ascent_raw * scale);
    return px > 0 ? px : (font_size_px * 4) / 5;
}

static bool is_zero_width_cp(uint32_t cp) {
    return (cp >= 0x200BU && cp <= 0x200FU) ||
           (cp >= 0xFE00U && cp <= 0xFE0FU) ||
           cp == 0xFEFFU;
}

static inline uint32_t hash_adv_key(uint32_t cp, uint8_t rkey, uint8_t sz) {
    uint32_t h = cp * 2654435761U;
    h ^= ((uint32_t)rkey << 16) | (uint32_t)sz;
    return h ^ (h >> 11);
}

int pp_font_measure_advance(pp_font_role_t role, uint8_t font_size_px, uint32_t codepoint) {
    if (is_zero_width_cp(codepoint)) return 0;
    if (codepoint == 0x3000U) return font_size_px; // 全角空格精确 1em / Fullwidth ideographic space
    if (codepoint == ' ') return (font_size_px * 33 + 50) / 100;

    const uint8_t rkey = role_to_cache_key(role);
    const uint32_t idx = hash_adv_key(codepoint, rkey, font_size_px) & (ADV_CACHE_BUCKETS - 1U);
    adv_cache_node_t *ac = &s_adv_cache[idx];
    if (ac->generation == s_adv_gen &&
        ac->codepoint == codepoint &&
        ac->role_key == rkey &&
        ac->size_px == font_size_px) {
        return (int)ac->advance_x;
    }

    int g = 0;
    slot_id_t sid = resolve_slot_for_cp(role, codepoint, &g);
    if (!s_slots[sid].ready) return font_size_px;

    float scale = s_slots[sid].scale_per_px * (float)font_size_px;
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&s_slots[sid].info, g, &adv, &lsb);
    int px = (int)lroundf((float)adv * scale);
    if (px <= 0) {
        px = (codepoint >= 0x2E80U) ? font_size_px : (font_size_px / 2);
    }
    if (px > 255) px = 255;

    ac->codepoint  = codepoint;
    ac->role_key   = rkey;
    ac->size_px    = font_size_px;
    ac->advance_x  = (uint8_t)px;
    ac->generation = s_adv_gen;
    return px;
}

/* ---- 4 档亚像素合成加粗与 4 档 Gamma/二值量化 ---- */
/* ---- 4-Level Synthetic Bold & 4-Level Gamma/Binary Quantization ---- */

static inline uint32_t hash_glyph_key(uint32_t cp, uint8_t rkey, uint8_t sz, uint8_t wt, uint8_t ct) {
    uint32_t h = cp * 2654435761U;
    h ^= ((uint32_t)rkey << 24) | ((uint32_t)sz << 16) | ((uint32_t)wt << 8) | ct;
    return h ^ (h >> 13);
}

static inline bool glyph_node_alive(const glyph_cache_node_t *node) {
    return node->bank < 2U && node->generation == s_bank_gen[node->bank];
}

bool pp_font_get_glyph(pp_font_role_t role, uint8_t font_size_px,
                       uint8_t weight_level, uint8_t contrast_mode,
                       uint32_t codepoint, pp_glyph_t *out_glyph) {
    if (!out_glyph) return false;
    if (is_zero_width_cp(codepoint)) {
        memset(out_glyph, 0, sizeof(*out_glyph));
        return true;
    }
    if (weight_level > 3) weight_level = 3;
    if (contrast_mode > 3) contrast_mode = 3;
    if (role == PP_FONT_ROLE_HEADING && weight_level < 2) {
        weight_level = 2;
    }

    const uint8_t rkey = role_to_cache_key(role);
    const uint32_t set_idx = hash_glyph_key(codepoint, rkey, font_size_px, weight_level, contrast_mode)
                             & (GLYPH_HASH_SETS - 1U);
    glyph_cache_node_t *way0 = s_hash_nodes ? &s_hash_nodes[set_idx * GLYPH_HASH_WAYS] : NULL;

    // 热路径优先查 2-Way 组相联字形缓存，命中时完全跳过 cmap 二分查找！
    // Check 2-way set-associative cache first to bypass stbtt_FindGlyphIndex on hits!
    if (way0 && s_pixel_pool) {
        for (uint32_t w = 0; w < GLYPH_HASH_WAYS; ++w) {
            glyph_cache_node_t *node = &way0[w];
            if (glyph_node_alive(node) &&
                node->codepoint == codepoint &&
                node->role_key == rkey &&
                node->size_px == font_size_px &&
                node->weight == weight_level &&
                node->contrast == contrast_mode) {
                out_glyph->x_off       = node->x_off;
                out_glyph->y_off       = node->y_off;
                out_glyph->width       = node->width;
                out_glyph->height      = node->height;
                out_glyph->advance_x   = node->advance_x;
                out_glyph->bitmap_4bpp = node->width > 0 ? (s_pixel_pool + node->data_offset) : NULL;
                // 简单 MRU 维护：命中 way1 时将其交换至 way0，避免高频汉字被淘汰。
                // Keep MRU entry in way0 so hot CJK glyphs survive set collisions.
                if (w == 1U) {
                    glyph_cache_node_t tmp = way0[0];
                    way0[0] = way0[1];
                    way0[1] = tmp;
                }
                return true;
            }
        }
    }

    int g_idx = 0;
    slot_id_t sid = resolve_slot_for_cp(role, codepoint, &g_idx);
    pp_font_slot_t *slot = &s_slots[sid];
    if (!slot->ready) return false;

    float scale = slot->scale_per_px * (float)font_size_px;
    int adv_raw = 0, lsb_raw = 0;
    stbtt_GetGlyphHMetrics(&slot->info, g_idx, &adv_raw, &lsb_raw);
    int adv_px = (int)lroundf((float)adv_raw * scale);
    if (codepoint == 0x3000U) adv_px = font_size_px;
    else if (codepoint == ' ' && adv_px <= 0) adv_px = (font_size_px * 33 + 50) / 100;
    else if (adv_px <= 0) adv_px = (codepoint >= 0x2E80U) ? font_size_px : (font_size_px / 2);
    if (adv_px > 255) adv_px = 255;

    // 顺手回填 advance 缓存，供后续排版与测量零查表命中。
    // Populate advance cache on miss so subsequent typesetting reuses it directly.
    {
        const uint32_t aidx = hash_adv_key(codepoint, rkey, font_size_px) & (ADV_CACHE_BUCKETS - 1U);
        s_adv_cache[aidx].codepoint  = codepoint;
        s_adv_cache[aidx].role_key   = rkey;
        s_adv_cache[aidx].size_px    = font_size_px;
        s_adv_cache[aidx].advance_x  = (uint8_t)adv_px;
        s_adv_cache[aidx].generation = s_adv_gen;
    }

    if (codepoint == ' ' || codepoint == 0x3000U || codepoint == '\t') {
        memset(out_glyph, 0, sizeof(*out_glyph));
        out_glyph->advance_x = (uint8_t)adv_px;
        return true;
    }

    int rast_glyph = g_idx;
    bool used_io_fallback = false;
    if (slot->streamed_glyf) {
        uint32_t scratch_used = 0;
        int next_child_slot = 2;
        if (!stage_streamed_glyph_into_slot(slot, g_idx, 0, &next_child_slot, &scratch_used, 0)) {
            // 流式外置字体读盘失败时自动降级到二级/内置常驻字体，绝不吐出空白洞导致页面缺字！
            // On streamed font read failure, fall back to resident SLOT_FALLBACK / SLOT_BUILTIN instead of blanks!
            bool recovered = false;
            const slot_id_t fb_chain[2] = { SLOT_FALLBACK, SLOT_BUILTIN };
            for (int fi = 0; fi < 2 && !recovered; ++fi) {
                slot_id_t fsid = fb_chain[fi];
                if (fsid == sid || !s_slots[fsid].ready) continue;
                int fg = stbtt_FindGlyphIndex(&s_slots[fsid].info, (int)codepoint);
                if (fg == 0) continue;
                if (s_slots[fsid].streamed_glyf) {
                    uint32_t fb_scratch = 0;
                    int fb_child = 2;
                    if (!stage_streamed_glyph_into_slot(&s_slots[fsid], fg, 0, &fb_child, &fb_scratch, 0)) {
                        continue;
                    }
                    rast_glyph = 0;
                } else {
                    rast_glyph = fg;
                }
                sid   = fsid;
                slot  = &s_slots[fsid];
                g_idx = fg;
                scale = slot->scale_per_px * (float)font_size_px;
                used_io_fallback = true;
                recovered = true;
            }
            if (!recovered) {
                memset(out_glyph, 0, sizeof(*out_glyph));
                out_glyph->advance_x = (uint8_t)adv_px;
                return true;
            }
        } else {
            rast_glyph = 0;
        }
    }

    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphBitmapBox(&slot->info, rast_glyph, scale, scale, &x0, &y0, &x1, &y1);
    int raw_w = x1 - x0;
    int raw_h = y1 - y0;

    if (raw_w <= 0 || raw_h <= 0 || raw_w > 120 || raw_h > 120) {
        memset(out_glyph, 0, sizeof(*out_glyph));
        out_glyph->advance_x = (uint8_t)adv_px;
        return true;
    }

    const int extra_w = (weight_level > 0) ? 1 : 0;
    const int extra_h = (weight_level >= 3) ? 1 : 0;
    const int dst_w   = raw_w + extra_w;
    const int dst_h   = raw_h + extra_h;

    if (!s_raster_scratch) {
        memset(out_glyph, 0, sizeof(*out_glyph));
        out_glyph->advance_x = (uint8_t)adv_px;
        return true;
    }
    // 使用常驻 PSRAM 工作平面替代 32KB 局部栈数组，杜绝深层 UI 视图栈溢出重启。
    // Use persistent PSRAM planes instead of 32KB stack arrays to prevent main-stack overflow.
    uint8_t *src_alpha  = s_raster_scratch;
    uint8_t *bold_alpha = s_raster_scratch + RASTER_PLANE_BYTES;
    const size_t alpha_bytes = (size_t)dst_w * (size_t)dst_h;
    memset(src_alpha, 0, alpha_bytes);
    stbtt_MakeGlyphBitmap(&slot->info, src_alpha, raw_w, raw_h, dst_w, scale, scale, rast_glyph);

    // 若光栅化因瞬态堆分配不足吐出全零像素，则禁止污染字形缓存。
    // Avoid poisoning the glyph cache if stbtt_MakeGlyphBitmap produced an all-blank plane on transient OOM.
    bool has_ink = false;
    for (size_t pi = 0; pi < alpha_bytes; ++pi) {
        if (src_alpha[pi] != 0) {
            has_ink = true;
            break;
        }
    }

    const uint8_t *quant_src = src_alpha;
    if (weight_level > 0) {
        quant_src = bold_alpha;
        for (int y = 0; y < dst_h; ++y) {
            const uint8_t *srow = &src_alpha[y * dst_w];
            const uint8_t *prow = (y > 0) ? &src_alpha[(y - 1) * dst_w] : NULL;
            uint8_t *drow = &bold_alpha[y * dst_w];
            for (int x = 0; x < dst_w; ++x) {
                int cur  = srow[x];
                int left = (x > 0) ? srow[x - 1] : 0;
                int v    = cur;
                if (weight_level == 1) {
                    // +1 微粗：亚像素半权横向叠加，繁复汉字不糊团。
                    // +1 Slight bold: half-weight horizontal blend without clogging dense CJK strokes.
                    v = cur + (left >> 1);
                } else if (weight_level == 2) {
                    // +2 中粗：水平 1px 最大值膨胀。
                    // +2 Medium bold: full 1px horizontal dilation.
                    v = cur > left ? cur : left;
                } else {
                    // +3 浓黑：水平 1px 膨胀 + 垂直 0.35 权重增强。
                    // +3 Heavy bold: 1px horizontal dilation + 0.35x vertical stroke boost.
                    int hmax = cur > left ? cur : left;
                    int up   = prow ? prow[x] : 0;
                    v = hmax + ((up * 90) >> 8);
                }
                drow[x] = (uint8_t)(v > 255 ? 255 : v);
            }
        }
    }

    const size_t stride_4bpp = (size_t)((dst_w + 1) / 2);
    const size_t packed_bytes = (stride_4bpp * (size_t)dst_h + 3U) & ~3U;

    static uint8_t s_fallback_glyph_4bpp[64 * 128];
    uint8_t *dst_4bpp = s_fallback_glyph_4bpp;
    uint32_t stored_off = 0;
    uint8_t  stored_bank = 0;
    bool can_cache = (way0 && s_pixel_pool && packed_bytes <= s_bank_cap &&
                      has_ink && !used_io_fallback);

    if (can_cache) {
        // 双区乒乓淘汰：活跃半区满时仅回收另一半区，保留刚热起来的 600+ 常用汉字，杜绝满池雪崩全 Miss！
        // Ping-pong dual-bank eviction: recycle only the older half-bank so hot glyphs survive!
        if (s_bank_used[s_active_bank] + packed_bytes > s_bank_cap) {
            s_active_bank ^= 1U;
            s_bank_used[s_active_bank] = 0;
            if (s_next_gen >= 0xFFFFFFFCU) {
                memset(s_hash_nodes, 0, sizeof(glyph_cache_node_t) * GLYPH_HASH_BUCKETS);
                s_bank_gen[0] = 1;
                s_bank_gen[1] = 2;
                s_next_gen    = 3;
            } else {
                s_bank_gen[s_active_bank] = s_next_gen++;
            }
        }
        stored_bank = s_active_bank;
        stored_off  = (uint32_t)((size_t)stored_bank * s_bank_cap + s_bank_used[stored_bank]);
        dst_4bpp    = s_pixel_pool + stored_off;
        s_bank_used[stored_bank] += packed_bytes;
    }

    const uint8_t *lut = s_gamma_lut[contrast_mode];
    for (int y = 0; y < dst_h; ++y) {
        const uint8_t *arow = &quant_src[y * dst_w];
        uint8_t *prow = &dst_4bpp[(size_t)y * stride_4bpp];
        for (int x = 0; x < dst_w; x += 2) {
            uint8_t g0 = lut[arow[x]];
            uint8_t g1 = (x + 1 < dst_w) ? lut[arow[x + 1]] : PP_GRAY_WHITE;
            prow[x >> 1] = (uint8_t)((g0 << 4) | (g1 & 0x0FU));
        }
    }

    out_glyph->x_off       = (int8_t)(x0 < -127 ? -127 : (x0 > 127 ? 127 : x0));
    out_glyph->y_off       = (int8_t)(y0 < -127 ? -127 : (y0 > 127 ? 127 : y0));
    out_glyph->width       = (uint8_t)dst_w;
    out_glyph->height      = (uint8_t)dst_h;
    out_glyph->advance_x   = (uint8_t)adv_px;
    out_glyph->bitmap_4bpp = dst_4bpp;

    if (can_cache) {
        // 将 way0 下移到 way1，新字形占据 way0（MRU）；若 way0 已失效则直接覆写 way0。
        // Demote live way0 to way1 and insert the new glyph into MRU way0.
        if (glyph_node_alive(&way0[0])) {
            way0[1] = way0[0];
        }
        glyph_cache_node_t *node = &way0[0];
        node->codepoint   = codepoint;
        node->role_key    = rkey;
        node->size_px     = font_size_px;
        node->weight      = weight_level;
        node->contrast    = contrast_mode;
        node->x_off       = out_glyph->x_off;
        node->y_off       = out_glyph->y_off;
        node->width       = out_glyph->width;
        node->height      = out_glyph->height;
        node->advance_x   = out_glyph->advance_x;
        node->bank        = stored_bank;
        node->data_offset = stored_off;
        node->generation  = s_bank_gen[stored_bank];
    }
    return true;
}

static void blend_glyph_to_canvas(pp_canvas_t *c, int pen_x, int baseline_y,
                                  const pp_glyph_t *g, uint8_t fg_gray4,
                                  int *io_dx0, int *io_dy0, int *io_dx1, int *io_dy1) {
    if (!c || !c->fb || !g || !g->bitmap_4bpp || g->width == 0 || g->height == 0) return;
    const int gx0 = pen_x + g->x_off;
    const int gy0 = baseline_y + g->y_off;
    const int stride = (g->width + 1) / 2;

    int rx0 = (gx0 < 0) ? -gx0 : 0;
    int ry0 = (gy0 < 0) ? -gy0 : 0;
    int rx1 = (gx0 + g->width > c->width) ? (c->width - gx0) : g->width;
    int ry1 = (gy0 + g->height > c->height) ? (c->height - gy0) : g->height;
    if (rx0 >= rx1 || ry0 >= ry1) return;

    if (gx0 + rx0 < *io_dx0) *io_dx0 = gx0 + rx0;
    if (gy0 + ry0 < *io_dy0) *io_dy0 = gy0 + ry0;
    if (gx0 + rx1 > *io_dx1) *io_dx1 = gx0 + rx1;
    if (gy0 + ry1 > *io_dy1) *io_dy1 = gy0 + ry1;

    const uint8_t fg = (uint8_t)(fg_gray4 & 0x0FU);
    for (int ry = ry0; ry < ry1; ++ry) {
        const uint8_t *srow = &g->bitmap_4bpp[ry * stride];
        uint8_t       *drow = &c->fb[(size_t)(gy0 + ry) * c->stride];
        for (int rx = rx0; rx < rx1; ++rx) {
            uint8_t b = srow[rx >> 1];
            if (b == 0xFFU && (rx & 1) == 0 && rx + 1 < rx1) { rx++; continue; }
            uint8_t g4 = (rx & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
            if (g4 == PP_GRAY_WHITE) continue;

            int dx = gx0 + rx;
            uint8_t *dp = &drow[dx >> 1];
            uint8_t bg = ((dx & 1) == 0) ? (uint8_t)(*dp >> 4) : (uint8_t)(*dp & 0x0FU);
            uint8_t out_g;
            if (g4 == PP_GRAY_BLACK) {
                out_g = fg;
            } else if (fg == PP_GRAY_BLACK && bg == PP_GRAY_WHITE) {
                out_g = g4;
            } else {
                uint8_t alpha15 = (uint8_t)(15U - g4);
                out_g = s_div15_lut[(uint32_t)fg * alpha15 + (uint32_t)bg * g4];
            }
            if ((dx & 1) == 0) *dp = (uint8_t)((*dp & 0x0FU) | (uint8_t)(out_g << 4));
            else               *dp = (uint8_t)((*dp & 0xF0U) | out_g);
        }
    }
}

int pp_font_measure_utf8(pp_font_role_t role, uint8_t font_size_px, const char *utf8) {
    if (!utf8) return 0;
    int total = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = pp_utf8_next(&p);
        if (!cp) break;
        total += pp_font_measure_advance(role, font_size_px, cp);
    }
    return total;
}

int pp_font_draw_utf8(pp_canvas_t *c, pp_font_role_t role, uint8_t font_size_px,
                      uint8_t weight_level, uint8_t contrast_mode, uint8_t fg_gray4,
                      int x, int y_top, int max_width_px, const char *utf8) {
    if (!c || !utf8 || !*utf8) return 0;
    const int ascent = pp_font_get_ascent(role, font_size_px);
    const int baseline = y_top + ascent;
    const int limit = max_width_px > 0 ? max_width_px : (c->width - x);
    // 先借用 advance 缓存做一次极速超宽判定，仅超宽时才测省略号宽度。
    // Fast-check overflow via advance cache; only query ellipsis width when truncation is needed.
    const bool needs_ellipsis = (pp_font_measure_utf8(role, font_size_px, utf8) > limit);
    const int ellipsis_w = needs_ellipsis ? pp_font_measure_advance(role, font_size_px, 0x2026U) : 0;

    int dx0 = c->width, dy0 = c->height, dx1 = 0, dy1 = 0;
    int cur_w = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = pp_utf8_next(&p);
        if (!cp) break;
        int adv = pp_font_measure_advance(role, font_size_px, cp);

        if (needs_ellipsis && *p && cur_w + adv + ellipsis_w > limit && cur_w > 0) {
            pp_glyph_t eg;
            if (pp_font_get_glyph(role, font_size_px, weight_level, contrast_mode, 0x2026U, &eg)) {
                blend_glyph_to_canvas(c, x + cur_w, baseline, &eg, fg_gray4, &dx0, &dy0, &dx1, &dy1);
                cur_w += eg.advance_x;
            }
            break;
        }
        if (cur_w + adv > limit && cur_w > 0) {
            break;
        }

        pp_glyph_t g;
        if (pp_font_get_glyph(role, font_size_px, weight_level, contrast_mode, cp, &g)) {
            blend_glyph_to_canvas(c, x + cur_w, baseline, &g, fg_gray4, &dx0, &dy0, &dx1, &dy1);
        }
        cur_w += adv;
    }
    if (dx1 > dx0 && dy1 > dy0) {
        hal_display_mark_dirty((uint16_t)dx0, (uint16_t)dy0, (uint16_t)(dx1 - dx0), (uint16_t)(dy1 - dy0));
    }
    return cur_w;
}
