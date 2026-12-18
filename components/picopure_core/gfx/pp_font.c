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
#include <limits.h>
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

#define GLYF_SCRATCH_CAP       (32U * 1024U)
#define SYNTH_LOCA_SLOTS       256
#define CFF_MAX_FDS            64
#define CFF_FDSEL_RESIDENT_CAP (16U * 1024U)

typedef struct {
    bool           ready;
    bool           streamed_glyf;      ///< true: 超大 TTF/TTC 按需流式读 glyf / streamed glyf mode
    bool           streamed_cff;       ///< true: 超大 CFF OTF/TTC 按需流式读 CharStrings / streamed CFF mode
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
    uint8_t       *orig_loca_copy;     ///< 常驻的原始 loca 表副本（NULL 时按需流式读取） / Resident orig loca (NULL = stream on demand)
    uint32_t       synth_loca_off;     ///< 合成缓冲内紧凑 loca 偏移（256 槽仅 1KB） / Patched compact loca offset in buf
    uint32_t       synth_glyf_off;     ///< 合成缓冲内 32KB 临时字形槽偏移 / Scratch glyf offset in buf
    // 流式 CFF (.otf / CFF .ttc) 状态 / Streamed CFF (.otf / CFF .ttc) state
    uint32_t       cff_file_off;
    uint32_t       cff_file_len;
    uint32_t       cff_cs_offs_file_off;
    uint32_t       cff_cs_data_file_off;
    uint16_t       cff_cs_count;
    uint8_t        cff_cs_offsize;
    uint32_t       cff_synth_cs_off;
    uint32_t       cff_synth_cs_cap;
    uint8_t        cff_fd_count;
    uint8_t        cff_fdsel_fmt;
    uint32_t       cff_fdsel_file_off;
    uint32_t       cff_fdsel_len;
    uint8_t       *cff_fdsel_resident;
    uint32_t       cff_fd_lsubr_off[CFF_MAX_FDS];
    uint32_t       cff_fd_lsubr_len[CFF_MAX_FDS];
    uint8_t       *cff_lsubr_buf;
    uint32_t       cff_lsubr_cap;
    int16_t        cff_loaded_fd;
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

static bool s_external_io_locked = false;

static bool reopen_streamed_slot_fp(pp_font_slot_t *s) {
    if (s_external_io_locked) return false;
    if (!s || !s->ready || (!s->streamed_glyf && !s->streamed_cff) || !s->file_path[0]) return false;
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

// 统一按需文件读辅助：遇休眠重挂载或瞬态读错时自动重开流式句柄重试一次。
// Streamed font read helper with one-shot handle reopen retry on stale handles or transient SD errors.
static bool streamed_slot_pread(pp_font_slot_t *s, uint64_t file_off, uint8_t *dst, size_t len) {
    if (!s || !dst || len == 0U || file_off > (uint64_t)LONG_MAX) return false;
    if (!s->fp && !reopen_streamed_slot_fp(s)) return false;
    if (fseek(s->fp, (long)file_off, SEEK_SET) == 0 && fread(dst, 1, len, s->fp) == len) {
        return true;
    }
    if (!reopen_streamed_slot_fp(s)) return false;
    return (fseek(s->fp, (long)file_off, SEEK_SET) == 0 && fread(dst, 1, len, s->fp) == len);
}

// 读取单个字形在原 glyf 表中的 [g0, g1) 跨度；若 orig_loca 未常驻则单次 4/8B 流式读取。
// Read original glyf [g0, g1) span for a glyph from resident orig_loca or via a single 4/8-byte file read.
static bool orig_glyf_span(pp_font_slot_t *s, int glyph, uint32_t *out_g0, uint32_t *out_g1) {
    if (!s || glyph < 0 || glyph >= (int)s->num_glyphs || !out_g0 || !out_g1) return false;
    const size_t esz = (s->index_to_loc_fmt == 0) ? 2U : 4U;
    const size_t off = (size_t)glyph * esz;
    if (off + esz * 2U > s->file_loca_len) return false;
    uint8_t raw[8];
    const uint8_t *src = NULL;
    if (s->orig_loca_copy) {
        src = s->orig_loca_copy + off;
    } else {
        if (!streamed_slot_pread(s, (uint64_t)s->file_loca_off + (uint64_t)off, raw, esz * 2U)) {
            return false;
        }
        src = raw;
    }
    if (s->index_to_loc_fmt == 0) {
        *out_g0 = (uint32_t)be16(src) * 2U;
        *out_g1 = (uint32_t)be16(src + 2) * 2U;
    } else {
        *out_g0 = be32(src);
        *out_g1 = be32(src + 4);
    }
    return true;
}

static void patch_synth_loca_entry(pp_font_slot_t *s, int glyph, uint32_t off, uint32_t len) {
    if (glyph < 0 || glyph + 1 >= SYNTH_LOCA_SLOTS) return;
    uint8_t *loca_p = s->buf + s->synth_loca_off;
    put_be32(loca_p + (size_t)glyph * 4U, off);
    put_be32(loca_p + (size_t)(glyph + 1) * 4U, off + len);
}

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

// 将目标字形（及其复合字形组件）装载至互不相邻的紧凑合成槽位 (0, 2, 4...)，彻底避免相邻 loca 覆盖。
// Stage target glyph at synthetic slot 0 and composite children at slots 2, 4, 6... inside compact synth_loca.
static bool stage_streamed_glyph_into_slot(pp_font_slot_t *s, int orig_glyph, int synth_slot,
                                           int *io_next_child_slot, uint32_t *io_scratch_used, int depth) {
    if (!s || !s->streamed_glyf || depth > 5) return false;
    if (orig_glyph < 0 || orig_glyph >= (int)s->num_glyphs) return false;
    if (synth_slot < 0 || synth_slot + 1 >= SYNTH_LOCA_SLOTS || synth_slot >= (int)s->num_glyphs) return false;

    uint32_t g0 = 0U, g1 = 0U;
    if (!orig_glyf_span(s, orig_glyph, &g0, &g1)) return false;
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
    if (!streamed_slot_pread(s, (uint64_t)s->file_glyf_off + (uint64_t)g0, dst, glen)) {
        return false;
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
            if (child_slot + 1 >= SYNTH_LOCA_SLOTS || child_slot >= (int)s->num_glyphs) {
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

/* ---- 精简单子表 cmap 挑选与流式 CFF (.otf / CFF .ttc) 解析 ---- */
/* ---- Single-Subtable cmap Picker & Streamed CFF (.otf / CFF .ttc) Engine ---- */

typedef struct {
    bool     valid;
    uint16_t fmt;
    uint32_t file_off;
    uint32_t sub_len;
} cmap_pick_t;

// 从多平台 cmap 中精选 stb_truetype 支持的最优单子表（剔除冗余子表与巨大 Format 14 变体表，省 50~200KB）。
// Pick the best Unicode subtable supported by stb_truetype (strips duplicate & huge Format 14 UVS subtables).
static void probe_best_cmap_subtables(FILE *f, sfnt_tbl_t cmap, cmap_pick_t *out_full, cmap_pick_t *out_bmp) {
    if (out_full) memset(out_full, 0, sizeof(*out_full));
    if (out_bmp)  memset(out_bmp, 0, sizeof(*out_bmp));
    if (!f || cmap.length < 12U) return;

    uint8_t chdr[4];
    if (fseek(f, (long)cmap.offset, SEEK_SET) != 0 || fread(chdr, 1, 4, f) != 4) return;
    uint16_t nsub = be16(chdr + 2);
    if (nsub == 0U || nsub > 64U || 4U + (uint32_t)nsub * 8U > cmap.length) return;

    uint8_t recs[64 * 8];
    if (fread(recs, 1, (size_t)nsub * 8U, f) != (size_t)nsub * 8U) return;

    for (uint16_t i = 0; i < nsub; ++i) {
        const uint8_t *r = recs + (size_t)i * 8U;
        uint16_t pid    = be16(r + 0);
        uint16_t eid    = be16(r + 2);
        uint32_t suboff = be32(r + 4);
        bool usable_enc = (pid == 3U && (eid == 1U || eid == 10U)) || (pid == 0U);
        if (!usable_enc || suboff + 8U > cmap.length) continue;

        uint8_t sh[8];
        if (fseek(f, (long)(cmap.offset + suboff), SEEK_SET) != 0 || fread(sh, 1, 8, f) != 8) continue;
        uint16_t fmt = be16(sh + 0);
        uint32_t slen = 0U;
        if (fmt == 12U || fmt == 13U) {
            slen = be32(sh + 4);
            if (slen < 16U) continue;
        } else if (fmt == 4U || fmt == 6U || fmt == 0U) {
            slen = be16(sh + 2);
            if (slen < 6U) continue;
        } else {
            continue;
        }
        if ((uint64_t)suboff + (uint64_t)slen > (uint64_t)cmap.length) continue;

        if (fmt == 12U || fmt == 13U) {
            if (out_full && (!out_full->valid || (fmt == 12U && out_full->fmt != 12U) ||
                             (fmt == out_full->fmt && slen < out_full->sub_len))) {
                out_full->valid    = true;
                out_full->fmt      = fmt;
                out_full->file_off = cmap.offset + suboff;
                out_full->sub_len  = slen;
            }
        } else {
            if (out_bmp && (!out_bmp->valid || (fmt == 4U && out_bmp->fmt != 4U) ||
                            (fmt == out_bmp->fmt && slen < out_bmp->sub_len))) {
                out_bmp->valid    = true;
                out_bmp->fmt      = fmt;
                out_bmp->file_off = cmap.offset + suboff;
                out_bmp->sub_len  = slen;
            }
        }
    }
}

static bool write_cmap_table_to_buf(FILE *f, sfnt_tbl_t raw_cmap, const cmap_pick_t *pick,
                                    uint8_t *dst, uint32_t *out_len) {
    if (pick && pick->valid) {
        const uint32_t total = 12U + pick->sub_len;
        put_be16(dst + 0, 0U);
        put_be16(dst + 2, 1U);
        put_be16(dst + 4, 3U); // Platform 3 = Microsoft Unicode
        put_be16(dst + 6, (pick->fmt >= 12U) ? 10U : 1U);
        put_be32(dst + 8, 12U);
        if (fseek(f, (long)pick->file_off, SEEK_SET) != 0 ||
            fread(dst + 12, 1, pick->sub_len, f) != pick->sub_len) {
            return false;
        }
        *out_len = total;
        return true;
    }
    if (fseek(f, (long)raw_cmap.offset, SEEK_SET) != 0 ||
        fread(dst, 1, raw_cmap.length, f) != raw_cmap.length) {
        return false;
    }
    *out_len = raw_cmap.length;
    return true;
}

static uint32_t cff_read_be_off(const uint8_t *p, uint8_t offsize) {
    uint32_t v = 0U;
    for (uint8_t i = 0; i < offsize; ++i) v = (v << 8) | p[i];
    return v;
}

typedef struct {
    uint16_t count;
    uint8_t  offsize;
    uint64_t offs_abs;
    uint64_t data_abs;
    uint64_t end_abs;
} cff_index_info_t;

static bool cff_probe_index(FILE *f, uint64_t abs_off, uint64_t cff_end, cff_index_info_t *out) {
    memset(out, 0, sizeof(*out));
    if (abs_off + 2ULL > cff_end || abs_off > (uint64_t)LONG_MAX) return false;
    uint8_t hdr[3];
    if (fseek(f, (long)abs_off, SEEK_SET) != 0 || fread(hdr, 1, 2, f) != 2) return false;
    uint16_t cnt = be16(hdr);
    out->count = cnt;
    if (cnt == 0U) {
        out->offs_abs = abs_off + 2ULL;
        out->data_abs = abs_off + 2ULL;
        out->end_abs  = abs_off + 2ULL;
        return true;
    }
    if (abs_off + 3ULL > cff_end || fread(hdr + 2, 1, 1, f) != 1) return false;
    uint8_t os = hdr[2];
    if (os < 1U || os > 4U) return false;
    uint64_t offs_abs = abs_off + 3ULL;
    uint64_t offs_end = offs_abs + ((uint64_t)cnt + 1ULL) * (uint64_t)os;
    if (offs_end > cff_end || offs_end - os > (uint64_t)LONG_MAX) return false;
    uint8_t last_raw[4] = { 0 };
    if (fseek(f, (long)(offs_end - os), SEEK_SET) != 0 || fread(last_raw, 1, os, f) != os) return false;
    uint32_t last_off = cff_read_be_off(last_raw, os);
    if (last_off < 1U) return false;
    uint64_t data_abs = offs_end - 1ULL;
    uint64_t end_abs  = data_abs + (uint64_t)last_off;
    if (end_abs > cff_end) return false;
    out->offsize  = os;
    out->offs_abs = offs_abs;
    out->data_abs = data_abs;
    out->end_abs  = end_abs;
    return true;
}

static bool cff_read_index_entry_span(FILE *f, const cff_index_info_t *idx, uint16_t item,
                                      uint64_t *out_abs, uint32_t *out_len) {
    if (!idx || item >= idx->count) return false;
    uint64_t pos = idx->offs_abs + (uint64_t)item * (uint64_t)idx->offsize;
    if (pos > (uint64_t)LONG_MAX) return false;
    uint8_t raw[8] = { 0 };
    size_t rd = (size_t)idx->offsize * 2U;
    if (fseek(f, (long)pos, SEEK_SET) != 0 || fread(raw, 1, rd, f) != rd) return false;
    uint32_t o0 = cff_read_be_off(raw, idx->offsize);
    uint32_t o1 = cff_read_be_off(raw + idx->offsize, idx->offsize);
    if (o0 < 1U || o1 < o0) return false;
    uint64_t a0 = idx->data_abs + (uint64_t)o0;
    uint64_t a1 = idx->data_abs + (uint64_t)o1;
    if (a1 > idx->end_abs) return false;
    *out_abs = a0;
    *out_len = o1 - o0;
    return true;
}

typedef struct {
    int32_t charstrings_off;
    int32_t cstype;
    int32_t fdarray_off;
    int32_t fdselect_off;
    int32_t private_len;
    int32_t private_off;
    int32_t subrs_rel_off;
} cff_dict_vals_t;

static void cff_parse_dict(const uint8_t *buf, size_t len, cff_dict_vals_t *out) {
    memset(out, 0, sizeof(*out));
    out->cstype = 2;
    int32_t vals[48];
    int nvals = 0;
    size_t i = 0U;
    while (i < len) {
        uint8_t b0 = buf[i++];
        if (b0 == 28U) {
            if (i + 2U > len) break;
            int16_t v = (int16_t)be16(buf + i);
            i += 2U;
            if (nvals < 48) vals[nvals++] = (int32_t)v;
        } else if (b0 == 29U) {
            if (i + 4U > len) break;
            int32_t v = (int32_t)be32(buf + i);
            i += 4U;
            if (nvals < 48) vals[nvals++] = v;
        } else if (b0 == 30U) {
            while (i < len) {
                uint8_t nb = buf[i++];
                if ((nb >> 4) == 0x0FU || (nb & 0x0FU) == 0x0FU) break;
            }
            if (nvals < 48) vals[nvals++] = 0;
        } else if (b0 >= 32U && b0 <= 246U) {
            if (nvals < 48) vals[nvals++] = (int32_t)b0 - 139;
        } else if (b0 >= 247U && b0 <= 250U) {
            if (i >= len) break;
            uint8_t b1 = buf[i++];
            if (nvals < 48) vals[nvals++] = ((int32_t)b0 - 247) * 256 + (int32_t)b1 + 108;
        } else if (b0 >= 251U && b0 <= 254U) {
            if (i >= len) break;
            uint8_t b1 = buf[i++];
            if (nvals < 48) vals[nvals++] = -((int32_t)b0 - 251) * 256 - (int32_t)b1 - 108;
        } else {
            uint16_t op = b0;
            if (op == 12U) {
                if (i >= len) break;
                op = (uint16_t)(0x100U | buf[i++]);
            }
            if (op == 17U && nvals >= 1)         out->charstrings_off = vals[0];
            else if (op == 18U && nvals >= 2)    { out->private_len = vals[0]; out->private_off = vals[1]; }
            else if (op == 19U && nvals >= 1)    out->subrs_rel_off = vals[0];
            else if (op == 0x106U && nvals >= 1) out->cstype = vals[0];
            else if (op == 0x124U && nvals >= 1) out->fdarray_off = vals[0];
            else if (op == 0x125U && nvals >= 1) out->fdselect_off = vals[0];
            nvals = 0;
        }
    }
}

static int cff_resolve_fd(pp_font_slot_t *s, int glyph) {
    if (!s || s->cff_fd_count == 0U || glyph < 0 || glyph >= (int)s->cff_cs_count) return -1;
    if (s->cff_fdsel_fmt == 0U) {
        if (s->cff_fdsel_resident && (uint32_t)(1 + glyph) < s->cff_fdsel_len) {
            return (int)s->cff_fdsel_resident[1 + glyph];
        }
        uint8_t fd = 0U;
        if (!streamed_slot_pread(s, (uint64_t)s->cff_fdsel_file_off + 1ULL + (uint64_t)glyph, &fd, 1U)) {
            return -1;
        }
        return (int)fd;
    }
    if (s->cff_fdsel_fmt == 3U && s->cff_fdsel_resident && s->cff_fdsel_len >= 5U) {
        const uint8_t *p = s->cff_fdsel_resident;
        uint16_t nranges = be16(p + 1);
        if (5U + (uint32_t)nranges * 3U > s->cff_fdsel_len) return -1;
        uint16_t start = be16(p + 3);
        size_t pos = 5U;
        for (uint16_t r = 0; r < nranges; ++r) {
            uint8_t  v   = p[pos];
            uint16_t end = be16(p + pos + 1);
            pos += 3U;
            if (glyph >= (int)start && glyph < (int)end) return (int)v;
            start = end;
        }
    }
    return -1;
}

// 为流式 CFF 字体装填单字 CharString（写入 11B 单条目 CFF INDEX 头）及按需切换当前 FD Local Subrs。
// Stage a single glyph's CharString (wrapped in an 11B 1-entry CFF INDEX) and lazy-load its FD Local Subrs.
static bool stage_streamed_cff_glyph(pp_font_slot_t *s, int orig_glyph) {
    if (!s || !s->streamed_cff || orig_glyph < 0 || orig_glyph >= (int)s->cff_cs_count) return false;
    if (s->cff_cs_offsize < 1U || s->cff_cs_offsize > 4U) return false;

    uint8_t off_raw[8] = { 0 };
    const size_t rd_offs = (size_t)s->cff_cs_offsize * 2U;
    uint64_t off_pos = (uint64_t)s->cff_cs_offs_file_off + (uint64_t)orig_glyph * (uint64_t)s->cff_cs_offsize;
    if (!streamed_slot_pread(s, off_pos, off_raw, rd_offs)) return false;

    uint32_t o0 = cff_read_be_off(off_raw, s->cff_cs_offsize);
    uint32_t o1 = cff_read_be_off(off_raw + s->cff_cs_offsize, s->cff_cs_offsize);
    if (o0 < 1U || o1 < o0) return false;

    uint32_t cslen = o1 - o0;
    uint8_t *synth_cs = s->buf + s->cff_synth_cs_off;
    if (cslen == 0U) {
        if (s->cff_synth_cs_cap < 12U) return false;
        put_be16(synth_cs + 0, 1U);
        synth_cs[2] = 4U;
        put_be32(synth_cs + 3, 1U);
        put_be32(synth_cs + 7, 2U);
        synth_cs[11] = 0x0EU; // endchar
        s->info.charstrings.data   = synth_cs;
        s->info.charstrings.size   = 12;
        s->info.charstrings.cursor = 0;
        return true;
    }

    const uint64_t cff_end = (uint64_t)s->cff_file_off + (uint64_t)s->cff_file_len;
    const uint64_t cs_abs  = (uint64_t)s->cff_cs_data_file_off + (uint64_t)o0;
    if ((uint64_t)11U + (uint64_t)cslen > (uint64_t)s->cff_synth_cs_cap ||
        cs_abs + (uint64_t)cslen > cff_end) {
        return false;
    }

    if (!streamed_slot_pread(s, cs_abs, synth_cs + 11, cslen)) return false;
    put_be16(synth_cs + 0, 1U);
    synth_cs[2] = 4U;
    put_be32(synth_cs + 3, 1U);
    put_be32(synth_cs + 7, 1U + cslen);
    s->info.charstrings.data   = synth_cs;
    s->info.charstrings.size   = (int)(11U + cslen);
    s->info.charstrings.cursor = 0;

    if (s->cff_fd_count > 0U) {
        int fd = cff_resolve_fd(s, orig_glyph);
        if (fd < 0 || fd >= (int)s->cff_fd_count) return false;
        if (fd != (int)s->cff_loaded_fd) {
            uint32_t loff = s->cff_fd_lsubr_off[fd];
            uint32_t llen = s->cff_fd_lsubr_len[fd];
            if (loff == 0U || llen == 0U) {
                s->info.subrs.data   = NULL;
                s->info.subrs.size   = 0;
                s->info.subrs.cursor = 0;
            } else {
                if (!s->cff_lsubr_buf || llen > s->cff_lsubr_cap) return false;
                if (!streamed_slot_pread(s, (uint64_t)loff, s->cff_lsubr_buf, llen)) return false;
                s->info.subrs.data   = s->cff_lsubr_buf;
                s->info.subrs.size   = (int)llen;
                s->info.subrs.cursor = 0;
            }
            s->cff_loaded_fd = (int16_t)fd;
        }
    }
    return true;
}

static bool load_streamed_cff_slot(pp_font_slot_t *slot, FILE *f, const char *path,
                                   sfnt_tbl_t head, sfnt_tbl_t maxp, sfnt_tbl_t hhea,
                                   sfnt_tbl_t cmap, sfnt_tbl_t hmtx, sfnt_tbl_t cff,
                                   uint16_t num_glyphs, uint16_t num_hmetrics,
                                   uint8_t *arena_slice, size_t arena_cap) {
    if (!slot || !f || !arena_slice || cff.length < 16U) return false;
    const uint64_t cff_base = (uint64_t)cff.offset;
    const uint64_t cff_end  = cff_base + (uint64_t)cff.length;

    uint8_t chdr[4];
    if (fseek(f, (long)cff_base, SEEK_SET) != 0 || fread(chdr, 1, 4, f) != 4) return false;
    if (chdr[0] != 1U || chdr[2] < 4U || (uint64_t)chdr[2] >= (uint64_t)cff.length) return false;

    cff_index_info_t name_idx, top_idx, str_idx, gsub_idx, cs_idx;
    if (!cff_probe_index(f, cff_base + chdr[2], cff_end, &name_idx) ||
        !cff_probe_index(f, name_idx.end_abs, cff_end, &top_idx) || top_idx.count == 0U ||
        !cff_probe_index(f, top_idx.end_abs, cff_end, &str_idx) ||
        !cff_probe_index(f, str_idx.end_abs, cff_end, &gsub_idx)) {
        return false;
    }

    uint64_t td_abs = 0ULL;
    uint32_t td_len = 0U;
    // 探测阶段借用 arena_slice 首部 4KB 作临时 DICT 缓冲（正式写 SFNT 前尚未占用），零栈膨胀。
    // Borrow the first 4KB of arena_slice during probing as dict scratch (before writing SFNT) for zero stack bloat.
    uint8_t *dict_buf = arena_slice;
    const size_t dict_cap = (arena_cap >= 4096U) ? 4096U : arena_cap;
    if (!cff_read_index_entry_span(f, &top_idx, 0U, &td_abs, &td_len) || td_len == 0U || td_len > dict_cap) {
        return false;
    }
    if (fseek(f, (long)td_abs, SEEK_SET) != 0 || fread(dict_buf, 1, td_len, f) != td_len) return false;
    cff_dict_vals_t td;
    cff_parse_dict(dict_buf, td_len, &td);
    if (td.cstype != 2 || td.charstrings_off <= 0 || (uint32_t)td.charstrings_off >= cff.length) {
        return false;
    }
    if (!cff_probe_index(f, cff_base + (uint64_t)td.charstrings_off, cff_end, &cs_idx) || cs_idx.count == 0U) {
        return false;
    }

    uint32_t gsub_len = (uint32_t)(gsub_idx.end_abs - str_idx.end_abs);
    if (gsub_len < 2U) gsub_len = 2U;

    uint8_t  fd_count = 0U;
    uint8_t  fdsel_fmt = 0U;
    uint32_t fdsel_file_off = 0U;
    uint32_t fdsel_len = 0U;
    uint32_t fd_lsubr_off[CFF_MAX_FDS];
    uint32_t fd_lsubr_len[CFF_MAX_FDS];
    memset(fd_lsubr_off, 0, sizeof(fd_lsubr_off));
    memset(fd_lsubr_len, 0, sizeof(fd_lsubr_len));
    uint32_t max_lsubr_len = 0U;

    if (td.fdarray_off > 0) {
        if (td.fdselect_off <= 0 || (uint32_t)td.fdarray_off >= cff.length ||
            (uint32_t)td.fdselect_off >= cff.length) {
            return false;
        }
        cff_index_info_t fd_idx;
        if (!cff_probe_index(f, cff_base + (uint64_t)td.fdarray_off, cff_end, &fd_idx) ||
            fd_idx.count == 0U || fd_idx.count > CFF_MAX_FDS) {
            return false;
        }
        fd_count = (uint8_t)fd_idx.count;
        for (uint16_t fi = 0; fi < fd_idx.count; ++fi) {
            uint64_t fa = 0ULL;
            uint32_t fl = 0U;
            if (!cff_read_index_entry_span(f, &fd_idx, fi, &fa, &fl) || fl > dict_cap) return false;
            if (fl == 0U) continue;
            if (fseek(f, (long)fa, SEEK_SET) != 0 || fread(dict_buf, 1, fl, f) != fl) return false;
            cff_dict_vals_t fdv;
            cff_parse_dict(dict_buf, fl, &fdv);
            if (fdv.private_len > 0 && fdv.private_off > 0 &&
                (uint64_t)fdv.private_off + (uint64_t)fdv.private_len <= (uint64_t)cff.length) {
                uint32_t plen = (uint32_t)fdv.private_len;
                if (plen > dict_cap) plen = (uint32_t)dict_cap;
                if (fseek(f, (long)(cff_base + (uint64_t)fdv.private_off), SEEK_SET) != 0 ||
                    fread(dict_buf, 1, plen, f) != plen) {
                    return false;
                }
                cff_dict_vals_t pv;
                cff_parse_dict(dict_buf, plen, &pv);
                if (pv.subrs_rel_off > 0) {
                    uint64_t sub_abs = cff_base + (uint64_t)fdv.private_off + (uint64_t)pv.subrs_rel_off;
                    cff_index_info_t lsi;
                    if (!cff_probe_index(f, sub_abs, cff_end, &lsi)) return false;
                    uint32_t lsz = (uint32_t)(lsi.end_abs - sub_abs);
                    if (lsi.count > 0U && lsz > 2U) {
                        fd_lsubr_off[fi] = (uint32_t)sub_abs;
                        fd_lsubr_len[fi] = lsz;
                        if (lsz > max_lsubr_len) max_lsubr_len = lsz;
                    }
                }
            }
        }

        // 解析 FDSelect（支持 Format 0 与 Format 3；Format 3 通常仅数百字节可直接常驻）。
        // Probe FDSelect (Format 0 and Format 3; Format 3 is usually <1KB and stays resident in RAM).
        uint64_t fds_abs = cff_base + (uint64_t)td.fdselect_off;
        uint8_t fh[3];
        if (fds_abs + 3ULL > cff_end || fseek(f, (long)fds_abs, SEEK_SET) != 0 ||
            fread(fh, 1, 3, f) != 3) {
            return false;
        }
        fdsel_fmt      = fh[0];
        fdsel_file_off = (uint32_t)fds_abs;
        if (fdsel_fmt == 0U) {
            fdsel_len = 1U + (uint32_t)cs_idx.count;
        } else if (fdsel_fmt == 3U) {
            uint16_t nranges = be16(fh + 1);
            fdsel_len = 5U + (uint32_t)nranges * 3U;
        } else {
            return false;
        }
        if (fds_abs + (uint64_t)fdsel_len > cff_end) return false;
    } else if (td.private_len > 0 && td.private_off > 0 &&
               (uint64_t)td.private_off + (uint64_t)td.private_len <= (uint64_t)cff.length) {
        uint32_t plen = (uint32_t)td.private_len;
        if (plen > dict_cap) plen = (uint32_t)dict_cap;
        if (fseek(f, (long)(cff_base + (uint64_t)td.private_off), SEEK_SET) != 0 ||
            fread(dict_buf, 1, plen, f) != plen) {
            return false;
        }
        cff_dict_vals_t pv;
        cff_parse_dict(dict_buf, plen, &pv);
        if (pv.subrs_rel_off > 0) {
            uint64_t sub_abs = cff_base + (uint64_t)td.private_off + (uint64_t)pv.subrs_rel_off;
            cff_index_info_t lsi;
            if (!cff_probe_index(f, sub_abs, cff_end, &lsi)) return false;
            uint32_t lsz = (uint32_t)(lsi.end_abs - sub_abs);
            if (lsi.count > 0U && lsz > 2U) {
                fd_lsubr_off[0] = (uint32_t)sub_abs;
                fd_lsubr_len[0] = lsz;
                max_lsubr_len   = lsz;
            }
        }
    }

    // 挑选精简单子表 cmap（优先 Format 12 全字符集，超池时自动退选紧凑 Format 4 BMP 子表）。
    // Pick compact single-subtable cmap (prefer Format 12 full Unicode, else Format 4 BMP if needed to fit).
    cmap_pick_t cm_full, cm_bmp;
    probe_best_cmap_subtables(f, cmap, &cm_full, &cm_bmp);
    const cmap_pick_t *cm_use = cm_full.valid ? &cm_full : (cm_bmp.valid ? &cm_bmp : NULL);
    uint32_t cmap_out_len = cm_use ? (12U + cm_use->sub_len) : cmap.length;
    uint32_t hmtx_out_len = (uint32_t)num_hmetrics * 4U;
    if (hmtx_out_len > hmtx.length) hmtx_out_len = hmtx.length;

    const uint32_t synth_cff_cs_off = 4U + 6U + 11U + 2U + gsub_len;
    const uint32_t synth_cff_len    = synth_cff_cs_off + 6U;
    uint32_t cs_scratch_cap         = GLYF_SCRATCH_CAP;
    uint32_t fdsel_res_bytes        = (fd_count > 0U && fdsel_len <= CFF_FDSEL_RESIDENT_CAP) ? fdsel_len : 0U;

    uint64_t need = 12ULL + 6ULL * 16ULL +
        align4_u64(synth_cff_len) + align4_u64(cmap_out_len) +
        align4_u64(head.length) + align4_u64(hhea.length) +
        align4_u64(hmtx_out_len) + align4_u64(maxp.length) +
        (uint64_t)cs_scratch_cap + align4_u64(fdsel_res_bytes) + align4_u64(max_lsubr_len);
    if (need > (uint64_t)arena_cap && cm_use == &cm_full && cm_bmp.valid && cm_bmp.sub_len < cm_full.sub_len) {
        cm_use       = &cm_bmp;
        cmap_out_len = 12U + cm_bmp.sub_len;
        need = 12ULL + 6ULL * 16ULL +
            align4_u64(synth_cff_len) + align4_u64(cmap_out_len) +
            align4_u64(head.length) + align4_u64(hhea.length) +
            align4_u64(hmtx_out_len) + align4_u64(maxp.length) +
            (uint64_t)cs_scratch_cap + align4_u64(fdsel_res_bytes) + align4_u64(max_lsubr_len);
    }
    if (need > (uint64_t)arena_cap && cs_scratch_cap > 16384U) {
        cs_scratch_cap = 16384U;
        need -= 16384ULL;
    }
    if (need > (uint64_t)arena_cap || need > (uint64_t)UINT32_MAX) {
        return false;
    }
    if (fd_count > 0U && fdsel_fmt == 3U && fdsel_res_bytes == 0U) {
        return false;
    }

    // 组装紧凑内存 SFNT（OTTO）+ 极简合成 "CFF " 表（仅含真实 Global Subrs 与 6B 占位 CharStrings）。
    // Assemble compact synthetic OTTO SFNT + minimal "CFF " table (real Global Subrs + 6B dummy CharStrings).
    memcpy(arena_slice, "OTTO", 4);
    put_be16(arena_slice + 4, 6U);
    put_be16(arena_slice + 6, 64U);
    put_be16(arena_slice + 8, 2U);
    put_be16(arena_slice + 10, 32U);

    uint32_t cur = 12U + 6U * 16U;

    // Table 0: synthetic "CFF "
    uint8_t *rec0 = arena_slice + 12;
    memcpy(rec0, "CFF ", 4);
    put_be32(rec0 + 4, 0U);
    put_be32(rec0 + 8, cur);
    put_be32(rec0 + 12, synth_cff_len);
    uint8_t *cptr = arena_slice + cur;
    cptr[0] = 1U; cptr[1] = 0U; cptr[2] = 4U; cptr[3] = 4U; // Header (4B)
    cptr[4] = 0U; cptr[5] = 1U; cptr[6] = 1U; cptr[7] = 1U; cptr[8] = 2U; cptr[9] = 'A'; // Name INDEX (6B)
    // TopDict INDEX (11B): 1 entry = [29, be32(synth_cff_cs_off), 17]
    cptr[10] = 0U; cptr[11] = 1U; cptr[12] = 1U; cptr[13] = 1U; cptr[14] = 7U;
    cptr[15] = 29U;
    put_be32(cptr + 16, synth_cff_cs_off);
    cptr[20] = 17U;
    cptr[21] = 0U; cptr[22] = 0U; // Empty String INDEX (2B)
    if (gsub_idx.count > 0U && gsub_len > 2U) {
        if (fseek(f, (long)str_idx.end_abs, SEEK_SET) != 0 ||
            fread(cptr + 23, 1, gsub_len, f) != gsub_len) {
            return false;
        }
    } else {
        cptr[23] = 0U; cptr[24] = 0U;
    }
    // Dummy 1-entry CharStrings INDEX (6B)
    uint8_t *dcs = cptr + synth_cff_cs_off;
    dcs[0] = 0U; dcs[1] = 1U; dcs[2] = 1U; dcs[3] = 1U; dcs[4] = 2U; dcs[5] = 0x0EU;
    cur += (uint32_t)align4_u64(synth_cff_len);

    // Table 1: compact "cmap"
    uint32_t wrote_cmap = 0U;
    if (!write_cmap_table_to_buf(f, cmap, cm_use, arena_slice + cur, &wrote_cmap)) return false;
    uint8_t *rec1 = arena_slice + 12 + 16;
    memcpy(rec1, "cmap", 4);
    put_be32(rec1 + 4, 0U);
    put_be32(rec1 + 8, cur);
    put_be32(rec1 + 12, wrote_cmap);
    cur += (uint32_t)align4_u64(wrote_cmap);

    // Tables 2..5: head, hhea, hmtx (trimmed to num_hmetrics*4), maxp
    const char *tags4[4]   = { "head", "hhea", "hmtx", "maxp" };
    sfnt_tbl_t  srcs4[4]   = { head, hhea, { hmtx.offset, hmtx_out_len }, maxp };
    for (int i = 0; i < 4; ++i) {
        uint8_t *rec = arena_slice + 12 + (i + 2) * 16;
        memcpy(rec, tags4[i], 4);
        put_be32(rec + 4, 0U);
        put_be32(rec + 8, cur);
        put_be32(rec + 12, srcs4[i].length);
        if (fseek(f, (long)srcs4[i].offset, SEEK_SET) != 0 ||
            fread(arena_slice + cur, 1, srcs4[i].length, f) != srcs4[i].length) {
            return false;
        }
        cur += (uint32_t)align4_u64(srcs4[i].length);
    }

    uint32_t synth_cs_off = cur;
    memset(arena_slice + synth_cs_off, 0, cs_scratch_cap);
    cur += cs_scratch_cap;

    uint8_t *fdsel_ptr = NULL;
    if (fdsel_res_bytes > 0U) {
        fdsel_ptr = arena_slice + cur;
        if (fseek(f, (long)fdsel_file_off, SEEK_SET) != 0 ||
            fread(fdsel_ptr, 1, fdsel_res_bytes, f) != fdsel_res_bytes) {
            return false;
        }
        cur += (uint32_t)align4_u64(fdsel_res_bytes);
    }

    uint8_t *lsubr_ptr = NULL;
    if (max_lsubr_len > 0U) {
        lsubr_ptr = arena_slice + cur;
        cur += (uint32_t)align4_u64(max_lsubr_len);
    }

    if (!stbtt_InitFont(&slot->info, arena_slice, 0) || !cache_slot_vmetrics(slot)) {
        return false;
    }

    // 非 CID 字体若有 Local Subrs，一次性常驻加载；CID 字体在渲染时按当前 FD 惰性切入。
    // Preload Local Subrs once for non-CID OTF; CID fonts load the active FD's Local Subrs lazily.
    if (fd_count == 0U && fd_lsubr_len[0] > 0U && lsubr_ptr) {
        if (fseek(f, (long)fd_lsubr_off[0], SEEK_SET) != 0 ||
            fread(lsubr_ptr, 1, fd_lsubr_len[0], f) != fd_lsubr_len[0]) {
            return false;
        }
        slot->info.subrs.data   = lsubr_ptr;
        slot->info.subrs.size   = (int)fd_lsubr_len[0];
        slot->info.subrs.cursor = 0;
    }

    slot->ready                = true;
    slot->streamed_cff         = true;
    slot->fp                   = f;
    copy_cstr(slot->file_path, sizeof(slot->file_path), path);
    slot->buf                  = arena_slice;
    slot->buf_len              = cur;
    slot->owns_buf             = false;
    slot->num_glyphs           = num_glyphs;
    slot->cff_file_off         = cff.offset;
    slot->cff_file_len         = cff.length;
    slot->cff_cs_offs_file_off = (uint32_t)cs_idx.offs_abs;
    slot->cff_cs_data_file_off = (uint32_t)cs_idx.data_abs;
    slot->cff_cs_count         = cs_idx.count;
    slot->cff_cs_offsize       = cs_idx.offsize;
    slot->cff_synth_cs_off     = synth_cs_off;
    slot->cff_synth_cs_cap     = cs_scratch_cap;
    slot->cff_fd_count         = fd_count;
    slot->cff_fdsel_fmt        = fdsel_fmt;
    slot->cff_fdsel_file_off   = fdsel_file_off;
    slot->cff_fdsel_len        = fdsel_len;
    slot->cff_fdsel_resident   = fdsel_ptr;
    memcpy(slot->cff_fd_lsubr_off, fd_lsubr_off, sizeof(fd_lsubr_off));
    memcpy(slot->cff_fd_lsubr_len, fd_lsubr_len, sizeof(fd_lsubr_len));
    slot->cff_lsubr_buf        = lsubr_ptr;
    slot->cff_lsubr_cap        = max_lsubr_len;
    slot->cff_loaded_fd        = -1;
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
    // 仅查验 num_hmetrics*4 字节（运行期不读尾部 LSB 数组），兼容部分裁剪尾部 LSB 的中文字库。
    // Require only num_hmetrics*4 bytes (unused trailing LSBs are never read), supporting trimmed CJK fonts.
    uint64_t need_hmtx = (uint64_t)num_hmetrics * 4ULL;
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

    // 若为 OpenType CFF (.otf / CFF .ttc)：优先整表入池（小字体零磁盘 I/O），超出池容量时启用流式 CFF 切片加载！
    // OpenType CFF (.otf / CFF .ttc): load resident when small, else stream CharStrings & FD Local Subrs on demand!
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
        if (load_streamed_cff_slot(slot, f, path, head, maxp, hhea, cmap, hmtx, cff,
                                   num_glyphs, num_hmetrics, arena_slice, arena_cap)) {
            return true;
        }
        fclose(f);
        return false;
    }

    if (!loca.length || !glyf.length || loc_fmt > 1U) {
        fclose(f);
        return false;
    }
    // 紧凑合成 loca 仅需 256 槽（~1KB，较 65535 字形全表 262KB 立省 261KB PSRAM）！
    // Compact synth_loca needs only 256 slots (~1KB instead of 262KB for 65,535-glyph CJK fonts)!
    const uint32_t synth_loca_bytes = (uint32_t)(SYNTH_LOCA_SLOTS + 1) * 4U;

    // 精简 cmap 为单一最优 Unicode 子表，且 hmtx 仅保留 num_hmetrics*4 有效字宽（省去冗余子表与未用 LSB）。
    // Extract the single best Unicode cmap subtable and keep only num_hmetrics*4 advance entries in hmtx.
    cmap_pick_t cm_full, cm_bmp;
    probe_best_cmap_subtables(f, cmap, &cm_full, &cm_bmp);
    const cmap_pick_t *cm_use = cm_full.valid ? &cm_full : (cm_bmp.valid ? &cm_bmp : NULL);
    uint32_t cmap_out_len = cm_use ? (12U + cm_use->sub_len) : cmap.length;
    uint32_t hmtx_out_len = (uint32_t)num_hmetrics * 4U;
    if (hmtx_out_len > hmtx.length) hmtx_out_len = hmtx.length;

    uint64_t synth_sfnt_bytes64 = 12ULL + 7ULL * 16ULL +
        align4_u64(head.length) + align4_u64(maxp.length) +
        align4_u64(hhea.length) + align4_u64(cmap_out_len) +
        align4_u64(hmtx_out_len) + align4_u64(synth_loca_bytes) +
        (uint64_t)GLYF_SCRATCH_CAP;
    if (synth_sfnt_bytes64 > (uint64_t)arena_cap && cm_use == &cm_full &&
        cm_bmp.valid && cm_bmp.sub_len < cm_full.sub_len) {
        cm_use       = &cm_bmp;
        cmap_out_len = 12U + cm_bmp.sub_len;
        synth_sfnt_bytes64 = 12ULL + 7ULL * 16ULL +
            align4_u64(head.length) + align4_u64(maxp.length) +
            align4_u64(hhea.length) + align4_u64(cmap_out_len) +
            align4_u64(hmtx_out_len) + align4_u64(synth_loca_bytes) +
            (uint64_t)GLYF_SCRATCH_CAP;
    }
    if (synth_sfnt_bytes64 > (uint64_t)arena_cap || synth_sfnt_bytes64 > (uint64_t)UINT32_MAX) {
        fclose(f);
        return false;
    }

    const uint64_t orig_loca_aligned64 = align4_u64(loca.length);
    const bool keep_orig_loca = (synth_sfnt_bytes64 + orig_loca_aligned64 <= (uint64_t)arena_cap &&
                                 synth_sfnt_bytes64 + orig_loca_aligned64 <= (uint64_t)UINT32_MAX);
    const size_t orig_loca_aligned = keep_orig_loca ? (size_t)orig_loca_aligned64 : 0U;

    // 在合成 SFNT 中统一采用 32-bit long loca (indexToLocFormat = 1) 指向 32KB 临时槽。
    // Normalize the synthetic SFNT to 32-bit long loca pointing into the 32KB glyf scratch window.
    put_be32(arena_slice, 0x00010000U);
    put_be16(arena_slice + 4, 7);
    put_be16(arena_slice + 6, 64);
    put_be16(arena_slice + 8, 2);
    put_be16(arena_slice + 10, 48);

    uint32_t cur = 12U + 7U * 16U;
    uint32_t head_pos_in_buf = 0;

    // Table 0: compact "cmap"
    uint32_t wrote_cmap = 0U;
    if (!write_cmap_table_to_buf(f, cmap, cm_use, arena_slice + cur, &wrote_cmap)) {
        fclose(f);
        return false;
    }
    uint8_t *rec_cmap = arena_slice + 12;
    memcpy(rec_cmap, "cmap", 4);
    put_be32(rec_cmap + 4, 0);
    put_be32(rec_cmap + 8, cur);
    put_be32(rec_cmap + 12, wrote_cmap);
    cur += (uint32_t)align4_u64(wrote_cmap);

    // Tables 1..4: head, hhea, hmtx, maxp
    const char *tags[4] = { "head", "hhea", "hmtx", "maxp" };
    sfnt_tbl_t srcs[4]  = { head, hhea, { hmtx.offset, hmtx_out_len }, maxp };
    for (int i = 0; i < 4; ++i) {
        uint8_t *rec = arena_slice + 12 + (i + 1) * 16;
        memcpy(rec, tags[i], 4);
        put_be32(rec + 4, 0);
        put_be32(rec + 8, cur);
        put_be32(rec + 12, srcs[i].length);
        if (fseek(f, (long)srcs[i].offset, SEEK_SET) != 0 ||
            fread(arena_slice + cur, 1, srcs[i].length, f) != srcs[i].length) {
            fclose(f);
            return false;
        }
        if (i == 0) head_pos_in_buf = cur;
        cur += (uint32_t)align4_u64(srcs[i].length);
    }
    put_be16(arena_slice + head_pos_in_buf + 50, 1); // Force long 32-bit loca format

    // Table 5: compact synthetic 32-bit loca (256 slots = 1KB)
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

    // 余量充足时把原始 loca 表一并常驻 PSRAM；池紧凑时自动退化为按需 4/8B 单字读取。
    // Keep original loca resident when it fits; otherwise fall back seamlessly to on-demand 4/8B reads.
    uint8_t *orig_loca_ptr = NULL;
    if (keep_orig_loca) {
        orig_loca_ptr = arena_slice + cur;
        if (fseek(f, (long)loca.offset, SEEK_SET) != 0 ||
            fread(orig_loca_ptr, 1, loca.length, f) != loca.length) {
            fclose(f);
            return false;
        }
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
    // 浅睡前关闭外置流式字体（TTF/TTC/OTF）FILE 句柄（保留常驻表与惰性重开自愈能力）。
    // Close streamed external font FILE handles before sleep while preserving lazy self-heal reopen.
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if ((s_slots[i].streamed_glyf || s_slots[i].streamed_cff) && s_slots[i].fp) {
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
        if (s_slots[i].ready && (s_slots[i].streamed_glyf || s_slots[i].streamed_cff) && !s_slots[i].fp) {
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

    // 探测可选外置全字集兜底字库（兼容 fallback.ttf 与 fallback.otf），并动态紧缩划分 font_stream_pool：
    // 先按为 fallback 预留余量的上限试载主字体，若超大主字体装不下再开放 100% 池容量，
    // 装完后将精确剩余空间（16B 对齐）全额移交给 fallback，既保大字体必载又不浪费一字节池内存！
    // Probe optional fallback.ttf / fallback.otf and dynamically pack font_stream_pool (16-byte aligned):
    // leave headroom for fallback when possible, retry primary with 100% pool if huge, then give all remaining bytes to fallback.
    char fb_path[PP_MAX_PATH] = { 0 };
    bool has_fb = false;
    static const char *const k_fb_names[2] = { "fallback.ttf", "fallback.otf" };
    for (int fi = 0; fi < 2 && !has_fb; ++fi) {
        snprintf(fb_path, sizeof(fb_path), "%s/%s", fonts_dir, k_fb_names[fi]);
        FILE *fb_chk = fopen(fb_path, "rb");
        if (fb_chk) {
            has_fb = true;
            fclose(fb_chk);
        }
    }

    bool primary_ok = true;
    if (file_name && file_name[0] && s_stream_pool) {
        char full[PP_MAX_PATH];
        snprintf(full, sizeof(full), "%s/%s", fonts_dir, file_name);
        size_t first_cap = s_stream_cap;
        if (has_fb && s_stream_cap >= 768U * 1024U) {
            first_cap = (s_stream_cap - 384U * 1024U) & ~(size_t)15U;
        }
        primary_ok = load_slot_from_path(&s_slots[SLOT_PRIMARY], full, face_index,
                                         s_stream_pool, first_cap, false);
        if (!primary_ok && first_cap < s_stream_cap) {
            primary_ok = load_slot_from_path(&s_slots[SLOT_PRIMARY], full, face_index,
                                             s_stream_pool, s_stream_cap, false);
        }
    }

    size_t prim_used = 0U;
    if (s_slots[SLOT_PRIMARY].ready && !s_slots[SLOT_PRIMARY].owns_buf) {
        prim_used = (s_slots[SLOT_PRIMARY].buf_len + 15U) & ~(size_t)15U;
        if (prim_used > s_stream_cap) prim_used = s_stream_cap;
    }

    if (has_fb && s_stream_pool && s_stream_cap - prim_used >= 128U * 1024U) {
        (void)load_slot_from_path(&s_slots[SLOT_FALLBACK], fb_path, 0,
                                  s_stream_pool + prim_used, s_stream_cap - prim_used, false);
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
    int adv = 0;
    stbtt_GetGlyphHMetrics(&s_slots[sid].info, g, &adv, NULL);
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
    int adv_raw = 0;
    stbtt_GetGlyphHMetrics(&slot->info, g_idx, &adv_raw, NULL);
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
    if (slot->streamed_glyf || slot->streamed_cff) {
        bool staged_ok = false;
        if (slot->streamed_glyf) {
            uint32_t scratch_used = 0;
            int next_child_slot = 2;
            staged_ok = stage_streamed_glyph_into_slot(slot, g_idx, 0, &next_child_slot, &scratch_used, 0);
        } else {
            staged_ok = stage_streamed_cff_glyph(slot, g_idx);
        }
        if (!staged_ok) {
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
                } else if (s_slots[fsid].streamed_cff) {
                    if (!stage_streamed_cff_glyph(&s_slots[fsid], fg)) {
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
