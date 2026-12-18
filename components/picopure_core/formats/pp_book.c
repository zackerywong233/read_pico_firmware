/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：多格式流式电子书统一阅读引擎实现：
 *       1. 字节流滑动窗口族：TXT (UTF-8/GB18030/UTF-16)、Markdown (.md)、RTF (.rtf)；
 *       2. 章节/Spine 按需流式族：EPUB 2/3、Mobipocket (.mobi/.azw/.prc 无 DRM PalmDOC LZ77)、
 *          FictionBook (.fb2 / .fb2.zip 含内嵌注释与 Base64 插图)、漫画归档 (.cbz)、HTML (.html/.htm)。
 *
 * English: Unified multi-format streaming e-book engine supporting TXT, EPUB 2/3,
 * Markdown (.md), DRM-free Mobipocket (.mobi/.azw/.prc), FictionBook (.fb2/.fb2.zip),
 * Comic Book Archive (.cbz), HTML (.html/.htm), and RTF (.rtf) within static PSRAM arenas.
 *
 * 冻结：ZIP 解压采用 ESP32-S3 ROM miniz / stb inflate 双端无依赖通路，绝不整书解压。
 * Frozen: Inflate individual archive/PalmDOC entries on demand; never unpack an entire book.
 */

#include "pp_book.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef ESP_PLATFORM
#include "miniz.h"
#endif

extern int stbi_zlib_decode_noheader_buffer(char *obuffer, int olen, const char *ibuffer, int ilen);

/* ---- 常量与内部容器定义 / Limits & Internal Containers ---- */

#define EPUB_MAX_ZIP_ENTRIES 16384
#define EPUB_MAX_SPINE       2048
#define EPUB_MAX_BLOCKS      2048
#define FB2_MAX_BINARIES     32
#define MOBI_RECS_PER_SPINE  6

typedef struct {
    uint32_t local_hdr_off;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t name_hash;
    uint32_t name_off;                 ///< 在 zip_names 连续字符串池中的字节偏移 / Byte offset into zip_names pool
    uint16_t method;
} epub_zip_entry_t;

static inline const char *zip_entry_name(const char *names, const epub_zip_entry_t *e) {
    return (names && e) ? (names + e->name_off) : "";
}

typedef struct {
    uint32_t off;
    uint32_t len;
} slice_span_t;

typedef struct {
    char     id[48];
    uint32_t b64_off;
    uint32_t b64_len;
} fb2_binary_t;

typedef struct {
    uint16_t block_idx;
    uint32_t cp_idx;
    uint32_t byte_off;
    uint32_t spine_idx;
} page_hist_item_t;

struct pp_book_doc {
    pp_book_format_t fmt;
    FILE            *fp;
    uint32_t         file_size;
    uint32_t         crc32;
    char             path[PP_MAX_PATH];
    char             title[PP_MAX_NAME];
    char             author[64];
    char             badge[32];

    // 字节流窗口状态（TXT / MD / RTF）与内存窗口复用缓存
    pp_encoding_t    txt_enc;
    uint32_t         txt_bom_len;
    uint32_t         cur_byte_off;
    bool             stream_win_valid;
    uint32_t         stream_win_start;
    uint32_t         stream_win_end;
    bool             stream_win_unwrap;
    uint32_t         stream_win_pool_gen;
    int              rtf_uc_skip;

    // ZIP / Spine 结构状态（EPUB / CBZ / FB2.ZIP）
    uint16_t         zip_count;
    epub_zip_entry_t *zip_entries;
    char             *zip_names;       ///< 紧凑 NUL 分隔的条目名字符串池 / Compact NUL-separated entry name pool
    uint16_t         *zip_ht;          ///< O(1) 开放寻址 ZIP 路径哈希表（空槽=0xFFFF） / O(1) open-addressing ZIP path hash table
    uint32_t          zip_ht_mask;
    uint16_t         spine_count;
    uint16_t         spine_zip_idx[EPUB_MAX_SPINE];
    uint16_t         loaded_spine;
    bool             spine_ready;
    int32_t          cover_zip_idx;    ///< 内嵌封面 ZIP 索引（-1 表示无） / Embedded cover ZIP index (-1=none)

    // MOBI PalmDB 状态
    uint16_t         mobi_compression;
    uint16_t         mobi_text_recs;
    uint16_t         mobi_extra_flags;
    pp_encoding_t    mobi_enc;
    bool             mobi_enc_known;
    uint32_t        *mobi_rec_offs;
    uint16_t         mobi_total_recs;

    // FB2 / HTML 分片索引状态（按需分配，非 FB2/HTML 零占用）
    bool             fb2_is_zipped;
    uint16_t         fb2_zip_entry;
    slice_span_t    *sec_spans;
    uint8_t          fb2_bin_count;
    fb2_binary_t     fb2_bins[FB2_MAX_BINARIES];
    int8_t           fb2_cover_bin_idx; ///< FB2 封面 <binary> 索引（-1 表示无） / FB2 cover binary index (-1=none)

    // 当前窗口/当前章解析出的富文本块流（按需倍增至 EPUB_MAX_BLOCKS，避免未用时预占 336KB）
    uint16_t          block_count;
    uint16_t          block_cap;
    pp_rich_block_t  *blocks;
    uint16_t          cur_block_idx;
    uint32_t          cur_cp_in_block;
    pp_typeset_page_t last_laid_page;
    bool              has_last_page;

    // 目录与本章页内脚注表（目录表按需倍增至 PP_BOOK_MAX_CHAPTERS，普通书零浪费）
    // TOC table (grown on demand up to PP_BOOK_MAX_CHAPTERS) and per-chapter footnotes
    int                 chapter_count;
    int                 chapter_cap;
    pp_chapter_entry_t *chapters;
    // EPUB 目录项可选 #fragment 锚点（仅当目录含 #id 时按需分配，流式格式零占用）
    // Optional EPUB TOC #fragment IDs (allocated on demand only when fragments exist)
    char               *chapter_frag_pool;
    size_t              chapter_frag_used;
    size_t              chapter_frag_cap;
    uint32_t           *chapter_frag_off;
    uint16_t           *chapter_frag_block;
    uint16_t            loading_spine;
    bool                loading_spine_active;
    uint8_t             footnote_count;
    pp_footnote_entry_t footnotes[PP_BOOK_MAX_FOOTNOTES];

    // 历史翻页锚点栈
    int              hist_top;
    page_hist_item_t history[PP_BOOK_HISTORY_DEPTH];

    // 空闲预取下一页缓存（同章/同窗口零延迟翻页）
    pp_typeset_page_t *prefetch_page;
    bool               prefetch_valid;
    uint16_t           prefetch_w;
    uint16_t           prefetch_h;
    uint32_t           prefetch_cfg_hash;
    uint16_t           prefetch_from_spine;
    uint16_t           prefetch_from_blk;
    uint32_t           prefetch_from_cp;
    uint32_t           prefetch_from_byte;
    uint16_t           prefetch_to_blk;
    uint32_t           prefetch_to_cp;
    uint32_t           prefetch_to_byte;
};

static pp_psram_arenas_t *s_arenas = NULL;
static uint32_t           s_chapter_pool_gen = 1;

static uint32_t hash_layout_cfg(const pp_config_t *cfg) {
    if (!cfg) return 0;
    const uint8_t *p = (const uint8_t *)&cfg->style;
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < sizeof(cfg->style); ++i) {
        h ^= p[i];
        h *= 16777619U;
    }
    h ^= ((uint32_t)cfg->landscape_two_column << 16) |
         ((uint32_t)cfg->cjk_enhance_mode << 8) |
         (uint32_t)cfg->epub_image_mode;
    return h;
}

static inline void invalidate_prefetch(pp_book_doc_t *doc) {
    if (doc) doc->prefetch_valid = false;
}

void pp_book_bind_arenas(pp_psram_arenas_t *arenas) {
    s_arenas = arenas;
}

static bool is_byte_stream_fmt(pp_book_format_t fmt) {
    return (fmt == PP_FMT_TXT || fmt == PP_FMT_MD || fmt == PP_FMT_RTF);
}

// 按需倍增富文本块表（初始 128 块仅占 ~21KB，避免普通书籍/TXT 预占 336KB 连续 PSRAM）。
// Grow rich-block array on demand (starts at 128 blocks ~= 21KB instead of 336KB fixed per doc).
static pp_rich_block_t *doc_push_block(pp_book_doc_t *doc) {
    if (!doc || doc->block_count >= EPUB_MAX_BLOCKS) return NULL;
    if (doc->block_count >= doc->block_cap) {
        uint16_t next_cap = doc->block_cap ? (uint16_t)(doc->block_cap * 2U) : 128U;
        if (next_cap > EPUB_MAX_BLOCKS) next_cap = EPUB_MAX_BLOCKS;
        pp_rich_block_t *nb = (pp_rich_block_t *)hal_psram_alloc((size_t)next_cap * sizeof(pp_rich_block_t));
        if (!nb) return NULL;
        if (doc->blocks && doc->block_count > 0) {
            memcpy(nb, doc->blocks, (size_t)doc->block_count * sizeof(pp_rich_block_t));
        }
        if (doc->blocks) hal_psram_free(doc->blocks);
        doc->blocks    = nb;
        doc->block_cap = next_cap;
    }
    pp_rich_block_t *blk = &doc->blocks[doc->block_count++];
    memset(blk, 0, sizeof(*blk));
    return blk;
}

// 按需倍增目录表（初始 64 条仅占 ~6.6KB，支持多达 PP_BOOK_MAX_CHAPTERS=2048 章长篇小说）。
// Grow TOC array on demand (starts at 64 entries ~= 6.6KB; supports up to 2048-chapter novels).
static bool doc_ensure_chapter_cap(pp_book_doc_t *doc, int min_cap) {
    if (!doc || min_cap <= 0 || min_cap > PP_BOOK_MAX_CHAPTERS) return false;
    if (doc->chapter_cap >= min_cap && doc->chapters) return true;
    int next_cap = doc->chapter_cap ? (doc->chapter_cap * 2) : 64;
    while (next_cap < min_cap) next_cap *= 2;
    if (next_cap > PP_BOOK_MAX_CHAPTERS) next_cap = PP_BOOK_MAX_CHAPTERS;

    pp_chapter_entry_t *nc = (pp_chapter_entry_t *)hal_psram_alloc((size_t)next_cap * sizeof(pp_chapter_entry_t));
    if (!nc) return false;
    if (doc->chapters && doc->chapter_count > 0) {
        memcpy(nc, doc->chapters, (size_t)doc->chapter_count * sizeof(pp_chapter_entry_t));
    }

    if (doc->chapter_frag_off) {
        uint32_t *nf_off = (uint32_t *)hal_psram_alloc((size_t)next_cap * sizeof(uint32_t));
        uint16_t *nf_blk = (uint16_t *)hal_psram_alloc((size_t)next_cap * sizeof(uint16_t));
        if (!nf_off || !nf_blk) {
            hal_psram_free(nc);
            if (nf_off) hal_psram_free(nf_off);
            if (nf_blk) hal_psram_free(nf_blk);
            return false;
        }
        memset(nf_off, 0xFF, (size_t)next_cap * sizeof(uint32_t));
        memset(nf_blk, 0xFF, (size_t)next_cap * sizeof(uint16_t));
        if (doc->chapter_count > 0) {
            memcpy(nf_off, doc->chapter_frag_off, (size_t)doc->chapter_count * sizeof(uint32_t));
            if (doc->chapter_frag_block) {
                memcpy(nf_blk, doc->chapter_frag_block, (size_t)doc->chapter_count * sizeof(uint16_t));
            }
        }
        hal_psram_free(doc->chapter_frag_off);
        if (doc->chapter_frag_block) hal_psram_free(doc->chapter_frag_block);
        doc->chapter_frag_off   = nf_off;
        doc->chapter_frag_block = nf_blk;
    }

    if (doc->chapters) hal_psram_free(doc->chapters);
    doc->chapters    = nc;
    doc->chapter_cap = next_cap;
    return true;
}

static pp_chapter_entry_t *doc_push_chapter(pp_book_doc_t *doc) {
    if (!doc || doc->chapter_count >= PP_BOOK_MAX_CHAPTERS) return NULL;
    if (!doc_ensure_chapter_cap(doc, doc->chapter_count + 1)) return NULL;
    int idx = doc->chapter_count++;
    pp_chapter_entry_t *ce = &doc->chapters[idx];
    memset(ce, 0, sizeof(*ce));
    if (doc->chapter_frag_off)   doc->chapter_frag_off[idx]   = 0xFFFFFFFFU;
    if (doc->chapter_frag_block) doc->chapter_frag_block[idx] = 0xFFFFU;
    return ce;
}

static void doc_set_chapter_fragment(pp_book_doc_t *doc, int idx, const char *frag) {
    if (!doc || idx < 0 || idx >= doc->chapter_count || !frag || !frag[0]) return;
    if (!doc->chapter_frag_off) {
        int cap = doc->chapter_cap > 0 ? doc->chapter_cap : 64;
        doc->chapter_frag_off   = (uint32_t *)hal_psram_alloc((size_t)cap * sizeof(uint32_t));
        doc->chapter_frag_block = (uint16_t *)hal_psram_alloc((size_t)cap * sizeof(uint16_t));
        if (!doc->chapter_frag_off || !doc->chapter_frag_block) {
            if (doc->chapter_frag_off)   { hal_psram_free(doc->chapter_frag_off);   doc->chapter_frag_off   = NULL; }
            if (doc->chapter_frag_block) { hal_psram_free(doc->chapter_frag_block); doc->chapter_frag_block = NULL; }
            return;
        }
        memset(doc->chapter_frag_off, 0xFF, (size_t)cap * sizeof(uint32_t));
        memset(doc->chapter_frag_block, 0xFF, (size_t)cap * sizeof(uint16_t));
    }
    size_t flen = strlen(frag);
    if (flen > 96U) flen = 96U;
    if (doc->chapter_frag_used + flen + 1U > doc->chapter_frag_cap) {
        size_t next_cap = doc->chapter_frag_cap ? (doc->chapter_frag_cap * 2U) : 1024U;
        while (next_cap < doc->chapter_frag_used + flen + 1U) next_cap *= 2U;
        if (next_cap > 128U * 1024U) return;
        char *np = (char *)hal_psram_alloc(next_cap);
        if (!np) return;
        if (doc->chapter_frag_pool && doc->chapter_frag_used > 0U) {
            memcpy(np, doc->chapter_frag_pool, doc->chapter_frag_used);
        }
        if (doc->chapter_frag_pool) hal_psram_free(doc->chapter_frag_pool);
        doc->chapter_frag_pool = np;
        doc->chapter_frag_cap  = next_cap;
    }
    doc->chapter_frag_off[idx] = (uint32_t)doc->chapter_frag_used;
    memcpy(doc->chapter_frag_pool + doc->chapter_frag_used, frag, flen);
    doc->chapter_frag_pool[doc->chapter_frag_used + flen] = '\0';
    doc->chapter_frag_used += flen + 1U;
}

static void doc_reset_chapters(pp_book_doc_t *doc) {
    if (!doc) return;
    doc->chapter_count     = 0;
    doc->chapter_frag_used = 0;
    if (doc->chapter_frag_off && doc->chapter_cap > 0) {
        memset(doc->chapter_frag_off, 0xFF, (size_t)doc->chapter_cap * sizeof(uint32_t));
    }
    if (doc->chapter_frag_block && doc->chapter_cap > 0) {
        memset(doc->chapter_frag_block, 0xFF, (size_t)doc->chapter_cap * sizeof(uint16_t));
    }
}

/* ---- 格式识别与文件名探测 / Format Identification ---- */

pp_book_format_t pp_book_detect_format(const char *path) {
    if (!path) return PP_FMT_TXT;
    size_t n = strlen(path);
    if (n > 8 && strcasecmp(path + n - 8, ".fb2.zip") == 0) return PP_FMT_FB2;
    const char *ext = strrchr(path, '.');
    if (!ext) return PP_FMT_TXT;
    if (strcasecmp(ext, ".epub") == 0) return PP_FMT_EPUB;
    if (strcasecmp(ext, ".md") == 0 || strcasecmp(ext, ".markdown") == 0) return PP_FMT_MD;
    if (strcasecmp(ext, ".mobi") == 0 || strcasecmp(ext, ".azw") == 0 ||
        strcasecmp(ext, ".prc") == 0) return PP_FMT_MOBI;
    if (strcasecmp(ext, ".fb2") == 0 || strcasecmp(ext, ".fbz") == 0) return PP_FMT_FB2;
    if (strcasecmp(ext, ".cbz") == 0) return PP_FMT_CBZ;
    if (strcasecmp(ext, ".html") == 0 || strcasecmp(ext, ".htm") == 0 ||
        strcasecmp(ext, ".xhtml") == 0) return PP_FMT_HTML;
    if (strcasecmp(ext, ".rtf") == 0) return PP_FMT_RTF;
    return PP_FMT_TXT;
}

bool pp_book_is_supported_file(const char *filename) {
    if (!filename || filename[0] == '.') return false;
    size_t n = strlen(filename);
    if (n > 8 && strcasecmp(filename + n - 8, ".fb2.zip") == 0) return true;
    const char *ext = strrchr(filename, '.');
    if (!ext) return false;
    static const char *const k_exts[] = {
        ".txt", ".epub", ".md", ".markdown",
        ".mobi", ".azw", ".prc",
        ".fb2", ".fbz", ".cbz",
        ".html", ".htm", ".xhtml", ".rtf"
    };
    for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); ++i) {
        if (strcasecmp(ext, k_exts[i]) == 0) return true;
    }
    return false;
}

const char *pp_book_format_code(pp_book_format_t fmt) {
    switch (fmt) {
        case PP_FMT_EPUB: return "EPUB";
        case PP_FMT_MD:   return "MD";
        case PP_FMT_MOBI: return "MOBI";
        case PP_FMT_FB2:  return "FB2";
        case PP_FMT_CBZ:  return "CBZ";
        case PP_FMT_HTML: return "HTML";
        case PP_FMT_RTF:  return "RTF";
        default:          return "TXT";
    }
}

void pp_book_clean_filename_title(const char *path_or_name, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!path_or_name || !path_or_name[0]) return;

    const char *slash = strrchr(path_or_name, '/');
    const char *base  = slash ? (slash + 1) : path_or_name;
    if (strcasecmp(base, "welcome_guide.epub") == 0) {
        snprintf(out, cap, "墨简·上手手札");
        return;
    }

    size_t len = strlen(base);
    if (len > 8 && strcasecmp(base + len - 8, ".fb2.zip") == 0) {
        len -= 8;
    } else {
        const char *dot = strrchr(base, '.');
        if (dot && dot > base && pp_book_is_supported_file(base)) {
            len = (size_t)(dot - base);
        }
    }
    if (len >= cap) len = cap - 1;
    memcpy(out, base, len);
    out[len] = '\0';
}

/* ---- 字节序与无依赖解压基础函数 / Endian & Inflate Helpers ---- */

static uint32_t fnv1a_lower(const char *s) {
    uint32_t h = 2166136261U;
    if (!s) return h;
    for (; *s; ++s) {
        h ^= (uint8_t)tolower((unsigned char)*s);
        h *= 16777619U;
    }
    return h;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static bool raw_inflate_buf(const uint8_t *comp, size_t comp_len, uint8_t *dst,
                            size_t uncomp_len, size_t *out_actual) {
    if (uncomp_len == 0) {
        if (out_actual) *out_actual = 0;
        return true;
    }
#ifdef ESP_PLATFORM
    tinfl_decompressor *decomp = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
    if (decomp) {
        tinfl_init(decomp);
        size_t in_bytes = comp_len, out_bytes = uncomp_len;
        tinfl_status st = tinfl_decompress(decomp, comp, &in_bytes, dst, dst, &out_bytes,
                                           TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        hal_psram_free(decomp);
        if (st == TINFL_STATUS_DONE && out_bytes > 0) {
            if (out_actual) *out_actual = out_bytes;
            return true;
        }
    }
    // ROM tinfl 异常时的无依赖兜底解压通道 / Dependency-free fallback inflate
    int got_fb = stbi_zlib_decode_noheader_buffer((char *)dst, (int)uncomp_len,
                                                  (const char *)comp, (int)comp_len);
    if (got_fb > 0) {
        if (out_actual) *out_actual = (size_t)got_fb;
        return true;
    }
    return false;
#else
    int got = stbi_zlib_decode_noheader_buffer((char *)dst, (int)uncomp_len,
                                               (const char *)comp, (int)comp_len);
    if (got > 0) {
        if (out_actual) *out_actual = (size_t)got;
        return true;
    }
    return false;
#endif
}

static void transcode_bytes_to_utf8(pp_encoding_t enc, const uint8_t *src, size_t slen,
                                    char *dst, size_t dcap) {
    if (!dst || dcap == 0) return;
    if (enc == PP_ENC_UTF8 || enc == PP_ENC_UTF8_BOM) {
        size_t skip = (enc == PP_ENC_UTF8_BOM && slen >= 3 &&
                       src[0] == 0xEFU && src[1] == 0xBBU && src[2] == 0xBFU) ? 3 : 0;
        size_t copy = (slen - skip < dcap - 1) ? (slen - skip) : (dcap - 1);
        memcpy(dst, src + skip, copy);
        dst[copy] = '\0';
        return;
    }
    size_t pos = 0, out = 0;
    while (pos < slen && out + 5 < dcap) {
        size_t before = pos;
        uint32_t cp = pp_encoding_next_cp(enc, src, slen, &pos);
        if (pos == before || cp == 0) break;
        char u8[4];
        size_t n = pp_utf8_encode(cp, u8);
        memcpy(dst + out, u8, n);
        out += n;
    }
    dst[out] = '\0';
}

/* ---- 轻量只读 ZIP 中央目录解析器 / Lightweight Streaming ZIP Reader ---- */

static bool epub_zip_find_eocd_window(FILE *fp, uint32_t file_size, size_t window_sz,
                                      uint16_t *out_total, uint32_t *out_cd_sz, uint32_t *out_cd_off) {
    size_t tail_sz = file_size < window_sz ? file_size : window_sz;
    uint8_t *tail = (uint8_t *)hal_psram_alloc(tail_sz);
    if (!tail) return false;

    uint32_t tail_off = file_size - (uint32_t)tail_sz;
    bool ok = false;
    if (fseek(fp, (long)tail_off, SEEK_SET) == 0 && fread(tail, 1, tail_sz, fp) == tail_sz) {
        for (int i = (int)tail_sz - 22; i >= 0; --i) {
            if (le32(tail + i) == 0x06054B50U) {
                uint16_t cmt_len = le16(tail + i + 20);
                // 严格要求 EOCD 注释恰好结束于文件尾，杜绝伪签名误匹配。
                // Require EOCD comment to terminate at exact EOF to prevent spoofed signature matches.
                if ((size_t)i + 22U + cmt_len == tail_sz) {
                    *out_total  = le16(tail + i + 10);
                    *out_cd_sz  = le32(tail + i + 12);
                    *out_cd_off = le32(tail + i + 16);
                    ok = true;
                    break;
                }
            }
        }
    }
    hal_psram_free(tail);
    return ok;
}

// 16KB 滑窗流式读取 ZIP 中央目录，彻底消除大 EPUB 解析时同时驻留 up to 4MB cd_buf 与 entries+names 的峰值 PSRAM 尖峰。
// Stream ZIP Central Directory through a 16KB chunk window so large EPUBs never allocate a multi-MB cd_buf alongside entries+names.
typedef struct {
    FILE    *fp;
    uint8_t *buf;
    size_t   cap;
    size_t   pos;
    size_t   len;
    uint32_t base_off;
    uint32_t total_sz;
    uint32_t consumed;
} cd_stream_t;

static bool cd_stream_reset(cd_stream_t *cs, uint32_t base_off, uint32_t total_sz) {
    cs->base_off = base_off;
    cs->total_sz = total_sz;
    cs->consumed = 0U;
    cs->pos      = 0U;
    cs->len      = 0U;
#if LONG_MAX < UINT32_MAX
    if (base_off > (uint32_t)LONG_MAX) return false;
#endif
    return fseek(cs->fp, (long)base_off, SEEK_SET) == 0;
}

static bool cd_stream_read(cd_stream_t *cs, uint8_t *dst, size_t n) {
    if (n > (size_t)(cs->total_sz - cs->consumed)) return false;
    size_t done = 0U;
    while (done < n) {
        size_t avail = cs->len - cs->pos;
        if (avail > 0U) {
            size_t take = (n - done < avail) ? (n - done) : avail;
            if (dst) memcpy(dst + done, cs->buf + cs->pos, take);
            cs->pos      += take;
            cs->consumed += (uint32_t)take;
            done         += take;
            continue;
        }
        uint32_t file_rem = cs->total_sz - cs->consumed;
        size_t rem = n - done;
        if (!dst && rem >= cs->cap) {
            uint64_t next_off = (uint64_t)cs->base_off + (uint64_t)cs->consumed + (uint64_t)rem;
            if (next_off <= (uint64_t)LONG_MAX && fseek(cs->fp, (long)next_off, SEEK_SET) == 0) {
                cs->consumed += (uint32_t)rem;
                return true;
            }
        }
        size_t to_rd = ((uint32_t)cs->cap < file_rem) ? cs->cap : (size_t)file_rem;
        cs->pos = 0U;
        cs->len = fread(cs->buf, 1, to_rd, cs->fp);
        if (cs->len == 0U) return false;
    }
    return true;
}

static bool epub_zip_parse_cd(FILE *fp, uint32_t file_size,
                              epub_zip_entry_t **out_entries, char **out_names, uint16_t *out_count) {
    if (out_entries) *out_entries = NULL;
    if (out_names)   *out_names   = NULL;
    if (out_count)   *out_count   = 0;
    if (file_size < 22) return false;

    uint16_t total = 0;
    uint32_t cd_sz = 0, cd_off = 0;
    // 99.9% 的 EPUB 无 ZIP 注释，先读末尾 1KB 秒定位 EOCD；未命中再回退扫描 64KB。
    // Fast-path: probe the last 1 KB for EOCD first; fall back to full 64 KB window only if needed.
    if (!epub_zip_find_eocd_window(fp, file_size, 1024U, &total, &cd_sz, &cd_off)) {
        if (!epub_zip_find_eocd_window(fp, file_size, 65557U, &total, &cd_sz, &cd_off)) {
            return false;
        }
    }

    if (total == 0 || total > EPUB_MAX_ZIP_ENTRIES || cd_sz == 0 || cd_sz > 8U * 1024U * 1024U ||
        (uint64_t)cd_off + (uint64_t)cd_sz > (uint64_t)file_size) return false;

    const size_t chunk_cap = (cd_sz < 16384U) ? (size_t)cd_sz : 16384U;
    uint8_t *chunk_buf = (uint8_t *)hal_psram_alloc(chunk_cap);
    if (!chunk_buf) return false;

    cd_stream_t cs = { .fp = fp, .buf = chunk_buf, .cap = chunk_cap };
    if (!cd_stream_reset(&cs, cd_off, cd_sz)) {
        hal_psram_free(chunk_buf);
        return false;
    }

    // 第一遍流式统计有效条目数与紧凑名称池总字节数（零大块 cd_buf 分配）。
    // Pass 1: stream CD to count valid entries and exact NUL-terminated name pool bytes (zero cd_buf spike).
    uint16_t valid_cnt = 0;
    size_t names_bytes = 0;
    uint8_t hdr[46];
    for (uint16_t i = 0; i < total && cs.total_sz - cs.consumed >= 46U; ++i) {
        if ((i & 255U) == 0U) hal_yield();
        if (!cd_stream_read(&cs, hdr, 46U)) break;
        if (le32(hdr) != 0x02014B50U) break;
        uint16_t method = le16(hdr + 10);
        uint32_t csize  = le32(hdr + 20);
        uint32_t usize  = le32(hdr + 24);
        uint16_t nlen   = le16(hdr + 28);
        uint16_t elen   = le16(hdr + 30);
        uint16_t clen   = le16(hdr + 32);
        uint32_t lhoff  = le32(hdr + 42);
        size_t tail_skip = (size_t)nlen + (size_t)elen + (size_t)clen;
        if (tail_skip > (size_t)(cs.total_sz - cs.consumed)) break;
        bool bounds_ok = (lhoff < file_size && file_size - lhoff >= 30U &&
                          csize <= file_size - lhoff - 30U &&
                          (method != 0 || csize == usize));
        if ((method == 0 || method == 8) && nlen > 0 && nlen < 512U && bounds_ok) {
            valid_cnt++;
            names_bytes += (size_t)nlen + 1U;
        }
        if (tail_skip > 0U && !cd_stream_read(&cs, NULL, tail_skip)) break;
    }

    if (valid_cnt == 0 || names_bytes == 0) {
        hal_psram_free(chunk_buf);
        return false;
    }

    epub_zip_entry_t *ents = (epub_zip_entry_t *)hal_psram_alloc((size_t)valid_cnt * sizeof(epub_zip_entry_t));
    char *names = (char *)hal_psram_alloc(names_bytes);
    if (!ents || !names || !cd_stream_reset(&cs, cd_off, cd_sz)) {
        if (ents)  hal_psram_free(ents);
        if (names) hal_psram_free(names);
        hal_psram_free(chunk_buf);
        return false;
    }

    // 第二遍流式填充 24B 紧凑条目表与扁平字符串池。
    // Pass 2: stream CD again to populate compact 24-byte entries and flat string pool.
    uint16_t actual = 0;
    size_t name_cur = 0;
    for (uint16_t i = 0; i < total && actual < valid_cnt && cs.total_sz - cs.consumed >= 46U; ++i) {
        if ((i & 255U) == 0U) hal_yield();
        if (!cd_stream_read(&cs, hdr, 46U)) break;
        if (le32(hdr) != 0x02014B50U) break;
        uint16_t method = le16(hdr + 10);
        uint32_t csize  = le32(hdr + 20);
        uint32_t usize  = le32(hdr + 24);
        uint16_t nlen   = le16(hdr + 28);
        uint16_t elen   = le16(hdr + 30);
        uint16_t clen   = le16(hdr + 32);
        uint32_t lhoff  = le32(hdr + 42);
        size_t tail_skip = (size_t)nlen + (size_t)elen + (size_t)clen;
        if (tail_skip > (size_t)(cs.total_sz - cs.consumed)) break;

        bool bounds_ok = (lhoff < file_size && file_size - lhoff >= 30U &&
                          csize <= file_size - lhoff - 30U &&
                          (method != 0 || csize == usize));
        if ((method == 0 || method == 8) && nlen > 0 && nlen < 512U && bounds_ok &&
            name_cur + (size_t)nlen + 1U <= names_bytes) {
            epub_zip_entry_t *dst = &ents[actual++];
            dst->local_hdr_off = lhoff;
            dst->comp_size     = csize;
            dst->uncomp_size   = usize;
            dst->method        = method;
            dst->name_off      = (uint32_t)name_cur;
            if (!cd_stream_read(&cs, (uint8_t *)(names + name_cur), nlen)) {
                actual--;
                break;
            }
            // 统一将 Windows 反斜杠转为 '/' 并剥离前导 "./" 或 '/'，确保 O(1) zip_ht 精确命中。
            // Normalize '\\' to '/' and strip leading "./" or '/' so O(1) zip_ht hits reliably.
            char *en = names + name_cur;
            en[nlen] = '\0';
            for (uint16_t k = 0; k < nlen; ++k) {
                if (en[k] == '\\') en[k] = '/';
            }
            size_t lead = 0U;
            while (lead < nlen) {
                if (en[lead] == '/') { lead++; continue; }
                if (en[lead] == '.' && lead + 1U < nlen && en[lead + 1U] == '/') { lead += 2U; continue; }
                break;
            }
            size_t clean_len = (size_t)nlen - lead;
            if (lead > 0U) {
                memmove(en, en + lead, clean_len + 1U);
            }
            dst->name_hash = fnv1a_lower(en);
            name_cur += clean_len + 1U;
            size_t rest_skip = (size_t)elen + (size_t)clen;
            if (rest_skip > 0U && !cd_stream_read(&cs, NULL, rest_skip)) break;
        } else if (tail_skip > 0U) {
            if (!cd_stream_read(&cs, NULL, tail_skip)) break;
        }
    }
    hal_psram_free(chunk_buf);
    if (actual == 0) {
        hal_psram_free(ents);
        hal_psram_free(names);
        return false;
    }
    *out_entries = ents;
    *out_names   = names;
    *out_count   = actual;
    return true;
}

// 为 ZIP 条目表构建 2 的幂次开放寻址哈希表（空槽=0xFFFF），将大 EPUB 解析从 O(N²) 降至 O(N)。
// Build a power-of-two open-addressing hash table (empty=0xFFFF) over ZIP entries to turn O(N^2) mount into O(N).
static uint16_t *epub_zip_build_ht(const epub_zip_entry_t *ents, uint16_t count, uint32_t *out_mask) {
    if (out_mask) *out_mask = 0U;
    if (!ents || count == 0 || count >= 0xFFFFU) return NULL;
    uint32_t cap = 16U;
    while (cap < (uint32_t)count * 2U && cap < 65536U) cap <<= 1;
    uint16_t *ht = (uint16_t *)hal_psram_alloc((size_t)cap * sizeof(uint16_t));
    if (!ht) return NULL;
    memset(ht, 0xFF, (size_t)cap * sizeof(uint16_t));
    const uint32_t mask = cap - 1U;
    for (uint16_t i = 0; i < count; ++i) {
        uint32_t slot = ents[i].name_hash & mask;
        while (ht[slot] != 0xFFFFU) slot = (slot + 1U) & mask;
        ht[slot] = i;
    }
    if (out_mask) *out_mask = mask;
    return ht;
}

static int epub_zip_find_ht(const epub_zip_entry_t *ents, const char *names, uint16_t count,
                            const uint16_t *ht, uint32_t ht_mask, const char *name) {
    if (!ents || !names || !name || !name[0]) return -1;
    while (*name == '/') name++;
    uint32_t h = fnv1a_lower(name);
    if (ht && ht_mask > 0U) {
        uint32_t slot = h & ht_mask;
        for (uint32_t probe = 0; probe <= ht_mask; ++probe) {
            uint16_t idx = ht[slot];
            if (idx == 0xFFFFU) return -1;
            if (idx < count && ents[idx].name_hash == h) {
                const char *en = zip_entry_name(names, &ents[idx]);
                if (strcmp(en, name) == 0 || strcasecmp(en, name) == 0) {
                    return (int)idx;
                }
            }
            slot = (slot + 1U) & ht_mask;
        }
        return -1;
    }
    for (uint16_t i = 0; i < count; ++i) {
        if ((i & 511U) == 0U) hal_yield();
        const char *en = zip_entry_name(names, &ents[i]);
        if (ents[i].name_hash == h &&
            (strcmp(en, name) == 0 || strcasecmp(en, name) == 0)) {
            return (int)i;
        }
    }
    return -1;
}

static int epub_zip_find_image_ht(const epub_zip_entry_t *ents, const char *names, uint16_t count,
                                  const uint16_t *ht, uint32_t ht_mask, const char *path) {
    int iz = epub_zip_find_ht(ents, names, count, ht, ht_mask, path);
    if (iz >= 0) return iz;
    // 部分非规范 EPUB 的 img 相对路径层级有误，按文件名兜底精确匹配唯一图片。
    // Fallback to basename match for EPUBs with malformed relative image paths.
    const char *slash = path ? strrchr(path, '/') : NULL;
    const char *base  = slash ? (slash + 1) : path;
    if (!base || !base[0] || !ents || !names) return -1;
    for (uint16_t i = 0; i < count; ++i) {
        if ((i & 511U) == 0U) hal_yield();
        const char *en = zip_entry_name(names, &ents[i]);
        const char *es = strrchr(en, '/');
        const char *eb = es ? (es + 1) : en;
        if (strcasecmp(eb, base) == 0) return (int)i;
    }
    return -1;
}

static bool epub_zip_locate_data_offset(FILE *fp, const epub_zip_entry_t *ent, uint64_t *out_off) {
    if (!fp || !ent || !out_off) return false;
#if LONG_MAX < UINT32_MAX
    if (ent->local_hdr_off > (uint32_t)LONG_MAX) return false;
#endif
    uint8_t lhdr[30];
    if (fseek(fp, (long)ent->local_hdr_off, SEEK_SET) != 0 || fread(lhdr, 1, 30, fp) != 30) return false;
    if (le32(lhdr) != 0x04034B50U) return false;
    uint64_t data_off64 = (uint64_t)ent->local_hdr_off + 30ULL + le16(lhdr + 26) + le16(lhdr + 28);
    if (data_off64 > (uint64_t)LONG_MAX) return false;
    *out_off = data_off64;
    return true;
}

static bool epub_zip_extract_ex(FILE *fp, const epub_zip_entry_t *ent,
                                uint8_t *dst, size_t dst_cap, bool allow_truncate, size_t *out_len) {
    if (!fp || !ent || !dst || dst_cap == 0U) return false;
    if (!allow_truncate && ent->uncomp_size > dst_cap) return false;
    if ((ent->method != 0 && ent->method != 8) || ent->comp_size > 32U * 1024U * 1024U) return false;
    if (ent->method == 0 && ent->comp_size != ent->uncomp_size) return false;

    uint64_t data_off64 = 0ULL;
    if (!epub_zip_locate_data_offset(fp, ent, &data_off64)) return false;
    long data_off = (long)data_off64;

    if (ent->method == 0) {
        size_t to_rd = (ent->uncomp_size <= dst_cap) ? (size_t)ent->uncomp_size : dst_cap;
        if (to_rd > 0U && (fseek(fp, data_off, SEEK_SET) != 0 || fread(dst, 1, to_rd, fp) != to_rd)) {
            return false;
        }
        if (out_len) *out_len = to_rd;
        return true;
    }

    if (ent->uncomp_size == 0U) {
        if (out_len) *out_len = 0U;
        return true;
    }

#ifdef ESP_PLATFORM
    // ESP32-S3 真机使用 ROM tinfl 按 8KB 分块流式读取压缩流直解入 dst，彻底省去 up to 6MB 的整块 comp 分配！
    // On ESP32-S3, stream compressed input in 8KB chunks through ROM tinfl directly into dst (saves up to 6MB RAM).
    if (fseek(fp, data_off, SEEK_SET) == 0) {
        tinfl_decompressor *decomp = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
        const size_t in_cap = (ent->comp_size < 8192U) ? (ent->comp_size ? (size_t)ent->comp_size : 1U) : 8192U;
        uint8_t *in_buf = (uint8_t *)hal_psram_alloc(in_cap);
        if (decomp && in_buf) {
            tinfl_init(decomp);
            size_t comp_rem = ent->comp_size;
            size_t in_avail = 0U, in_pos = 0U, out_pos = 0U;
            bool stream_ok = false;
            bool need_refill = true;
            uint32_t iter = 0U;
            for (;;) {
                if ((++iter & 15U) == 0U) hal_yield();
                if (need_refill && comp_rem > 0U) {
                    size_t leftover = (in_pos < in_avail) ? (in_avail - in_pos) : 0U;
                    if (leftover > 0U && in_pos > 0U) {
                        memmove(in_buf, in_buf + in_pos, leftover);
                    }
                    in_pos   = 0U;
                    in_avail = leftover;
                    size_t space = in_cap - in_avail;
                    if (space > 0U) {
                        size_t want = (comp_rem < space) ? comp_rem : space;
                        size_t rd   = fread(in_buf + in_avail, 1, want, fp);
                        if (rd == 0U) {
                            comp_rem = 0U;
                        } else {
                            in_avail += rd;
                            comp_rem -= rd;
                        }
                    }
                    need_refill = false;
                }
                size_t in_bytes  = in_avail - in_pos;
                size_t out_bytes = dst_cap - out_pos;
                mz_uint32 flags  = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF |
                                   (comp_rem > 0U ? TINFL_FLAG_HAS_MORE_INPUT : 0U);
                tinfl_status st  = tinfl_decompress(decomp, in_buf + in_pos, &in_bytes,
                                                    dst, dst + out_pos, &out_bytes, flags);
                in_pos  += in_bytes;
                out_pos += out_bytes;
                if (st == TINFL_STATUS_DONE) {
                    stream_ok = (out_pos > 0U);
                    break;
                }
                if (st == TINFL_STATUS_HAS_MORE_OUTPUT) {
                    if (allow_truncate && out_pos > 0U) {
                        stream_ok = true;
                    }
                    break;
                }
                if (st < 0) break;
                if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
                    if (comp_rem == 0U) break;
                    if (in_bytes == 0U && out_bytes == 0U && in_avail >= in_cap && in_pos == 0U) break;
                    need_refill = true;
                } else if (in_pos >= in_avail && comp_rem > 0U) {
                    need_refill = true;
                }
            }
            hal_psram_free(in_buf);
            hal_psram_free(decomp);
            if (stream_ok) {
                if (out_len) *out_len = out_pos;
                return true;
            }
        } else {
            hal_psram_free(in_buf);
            hal_psram_free(decomp);
        }
    }
    if (allow_truncate && ent->uncomp_size > dst_cap) return false;
#endif

    size_t target_cap = ent->uncomp_size;
    uint8_t *tmp_full = NULL;
    uint8_t *out_dst  = dst;
    if (allow_truncate && ent->uncomp_size > dst_cap) {
        if (ent->uncomp_size > 4U * 1024U * 1024U) return false;
        tmp_full = (uint8_t *)hal_psram_alloc(ent->uncomp_size);
        if (!tmp_full) return false;
        out_dst = tmp_full;
    } else {
        target_cap = dst_cap;
    }

    uint8_t *comp = (uint8_t *)hal_psram_alloc(ent->comp_size ? ent->comp_size : 1U);
    if (!comp) {
        if (tmp_full) hal_psram_free(tmp_full);
        return false;
    }
    size_t actual = 0;
    bool ok = (fseek(fp, data_off, SEEK_SET) == 0 &&
               fread(comp, 1, ent->comp_size, fp) == ent->comp_size &&
               raw_inflate_buf(comp, ent->comp_size, out_dst, target_cap, &actual));
    hal_psram_free(comp);
    if (tmp_full) {
        if (ok) {
            size_t cp = (actual < dst_cap) ? actual : dst_cap;
            memcpy(dst, tmp_full, cp);
            actual = cp;
        }
        hal_psram_free(tmp_full);
    }
    if (ok && out_len) *out_len = actual;
    return ok;
}

static bool epub_zip_extract_to(FILE *fp, const epub_zip_entry_t *ent,
                                uint8_t *dst, size_t dst_cap, size_t *out_len) {
    return epub_zip_extract_ex(fp, ent, dst, dst_cap, false, out_len);
}

// 解压文本 XML/XHTML：优先复用静态 epub_inflate_pool，超大章节/超大 OPF/NCX 自动弹性借用临时 PSRAM（上限 3MB）；
// 当章节超出可用 PSRAM 且允许前缀截断时，安全回退到静态池前缀流式解压，杜绝单章超大导致整书打不开或崩溃。
// Extract XML/XHTML using static inflate pool when it fits, or bounded temporary PSRAM (up to 3MB);
// for huge XHTML chapters when PSRAM is tight and allow_truncate=true, fall back to prefix extraction into pool.
static uint8_t *epub_extract_text_buf_ex(FILE *fp, const epub_zip_entry_t *ent,
                                         uint8_t *pool, size_t pool_cap,
                                         bool allow_truncate,
                                         size_t *out_len, bool *out_heap) {
    *out_heap = false;
    if (!fp || !ent || !pool || pool_cap < 2U) return NULL;
    uint8_t *dst = pool;
    size_t   cap = pool_cap;
    bool trunc_fallback = false;
    if (ent->uncomp_size + 1U > pool_cap) {
        if (ent->uncomp_size <= 3U * 1024U * 1024U) {
            dst = (uint8_t *)hal_psram_alloc(ent->uncomp_size + 1U);
        } else {
            dst = NULL;
        }
        if (dst) {
            cap = ent->uncomp_size + 1U;
            *out_heap = true;
        } else if (allow_truncate) {
            dst = pool;
            cap = pool_cap;
            trunc_fallback = true;
        } else {
            return NULL;
        }
    }
    size_t got = 0;
    if (!epub_zip_extract_ex(fp, ent, dst, cap - 1U, trunc_fallback, &got)) {
        if (*out_heap) hal_psram_free(dst);
        *out_heap = false;
        return NULL;
    }
    dst[got] = '\0';
    if (out_len) *out_len = got;
    return dst;
}

static uint8_t *epub_extract_text_buf(FILE *fp, const epub_zip_entry_t *ent,
                                      uint8_t *pool, size_t pool_cap,
                                      size_t *out_len, bool *out_heap) {
    return epub_extract_text_buf_ex(fp, ent, pool, pool_cap, false, out_len, out_heap);
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void resolve_epub_rel_path_ex(const char *base_file, const char *href, bool decode_pct,
                                     char *out, size_t cap) {
    char combined[PP_MAX_PATH * 3] = { 0 };
    if (!href) { out[0] = '\0'; return; }

    char clean_href[PP_MAX_PATH * 2];
    size_t hi = 0;
    for (size_t i = 0; href[i] && href[i] != '#' && href[i] != '?' && hi + 1 < sizeof(clean_href); ++i) {
        if (decode_pct && href[i] == '%' && href[i + 1] && href[i + 2]) {
            int h1 = hex_nibble(href[i + 1]);
            int h2 = hex_nibble(href[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                clean_href[hi++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        }
        clean_href[hi++] = (href[i] == '\\') ? '/' : href[i];
    }
    clean_href[hi] = '\0';

    if (clean_href[0] == '/') {
        snprintf(combined, sizeof(combined), "%s", clean_href + 1);
    } else {
        const char *slash = base_file ? strrchr(base_file, '/') : NULL;
        if (slash) {
            size_t dlen = (size_t)(slash - base_file);
            snprintf(combined, sizeof(combined), "%.*s/%s", (int)dlen, base_file, clean_href);
        } else {
            snprintf(combined, sizeof(combined), "%s", clean_href);
        }
    }

    const char *segs[32];
    int nseg = 0;
    char *tok = combined;
    while (*tok) {
        char *next = strchr(tok, '/');
        if (next) *next = '\0';
        if (tok[0] == '\0' || strcmp(tok, ".") == 0) {
            // ignore
        } else if (strcmp(tok, "..") == 0) {
            if (nseg > 0) nseg--;
        } else if (nseg < 32) {
            segs[nseg++] = tok;
        }
        if (!next) break;
        tok = next + 1;
    }

    size_t pos = 0;
    for (int i = 0; i < nseg && pos + 2 < cap; ++i) {
        if (i > 0) out[pos++] = '/';
        size_t sl = strlen(segs[i]);
        if (pos + sl >= cap) sl = cap - 1 - pos;
        memcpy(out + pos, segs[i], sl);
        pos += sl;
    }
    out[pos] = '\0';
}

static void resolve_epub_rel_path(const char *base_file, const char *href, char *out, size_t cap) {
    resolve_epub_rel_path_ex(base_file, href, true, out, cap);
}

static void extract_epub_fragment(const char *href, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!href) return;
    const char *hash = strchr(href, '#');
    if (!hash || !hash[1]) return;
    hash++;
    size_t oi = 0;
    for (size_t i = 0; hash[i] && hash[i] != '?' && oi + 1 < cap; ++i) {
        if (hash[i] == '%' && hash[i + 1] && hash[i + 2]) {
            int h1 = hex_nibble(hash[i + 1]);
            int h2 = hex_nibble(hash[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                out[oi++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        }
        out[oi++] = hash[i];
    }
    out[oi] = '\0';
}

static int epub_resolve_zip_idx(const pp_book_doc_t *doc, const char *base_file,
                                const char *href, bool is_img) {
    char target[PP_MAX_PATH];
    resolve_epub_rel_path_ex(base_file, href, true, target, sizeof(target));
    int zidx = is_img
        ? epub_zip_find_image_ht(doc->zip_entries, doc->zip_names, doc->zip_count,
                                 doc->zip_ht, doc->zip_ht_mask, target)
        : epub_zip_find_ht(doc->zip_entries, doc->zip_names, doc->zip_count,
                           doc->zip_ht, doc->zip_ht_mask, target);
    if (zidx < 0 && href && strchr(href, '%') != NULL) {
        // 兜底：少数 EPUB 归档内文件名保留原始 %XX 转义，回退按未解码路径再查一次。
        // Fallback: retry without %XX decoding for EPUBs whose ZIP entries store literal %XX.
        resolve_epub_rel_path_ex(base_file, href, false, target, sizeof(target));
        zidx = is_img
            ? epub_zip_find_image_ht(doc->zip_entries, doc->zip_names, doc->zip_count,
                                     doc->zip_ht, doc->zip_ht_mask, target)
            : epub_zip_find_ht(doc->zip_entries, doc->zip_names, doc->zip_count,
                               doc->zip_ht, doc->zip_ht_mask, target);
    }
    return zidx;
}

/* ---- XML / HTML 属性、实体与 Base64 辅助 / Markup & Base64 Helpers ---- */

static bool xml_extract_attr(const char *tag, const char *attr_name, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!tag || !attr_name || !attr_name[0]) return false;
    const size_t nlen = strlen(attr_name);
    char in_quote = 0;
    for (const char *p = tag; *p && *p != '>'; ++p) {
        if (in_quote) {
            if (*p == in_quote) in_quote = 0;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            in_quote = *p;
            continue;
        }
        if (strncasecmp(p, attr_name, nlen) != 0) continue;
        bool left_ok = (p == tag) || isspace((unsigned char)p[-1]) || p[-1] == ':';
        const char *eq = p + nlen;
        while (*eq == ' ' || *eq == '\t') eq++;
        if (left_ok && *eq == '=') {
            eq++;
            while (*eq == ' ' || *eq == '\t') eq++;
            char quote = (*eq == '"' || *eq == '\'') ? *eq++ : 0;
            size_t i = 0;
            while (*eq &&
                   ((quote && *eq != quote) ||
                    (!quote && !isspace((unsigned char)*eq) && *eq != '>' && *eq != '/')) &&
                   i + 1 < cap) {
                if (*eq == '&') {
                    if (strncmp(eq, "&amp;", 5) == 0)       { out[i++] = '&'; eq += 5; continue; }
                    if (strncmp(eq, "&lt;", 4) == 0)        { out[i++] = '<'; eq += 4; continue; }
                    if (strncmp(eq, "&gt;", 4) == 0)        { out[i++] = '>'; eq += 4; continue; }
                    if (strncmp(eq, "&quot;", 6) == 0)      { out[i++] = '"'; eq += 6; continue; }
                    if (strncmp(eq, "&apos;", 6) == 0)      { out[i++] = '\''; eq += 6; continue; }
                }
                out[i++] = *eq++;
            }
            out[i] = '\0';
            return true;
        }
    }
    return false;
}

static bool html_entity_eq(const char *s, size_t len, const char *lit) {
    return strlen(lit) == len && memcmp(s, lit, len) == 0;
}

static uint32_t decode_html_entity(const char **p, const char *end) {
    const char *s = *p;
    const char *semi = NULL;
    for (size_t i = 0; i <= 12U; ++i) {
        if (end && s + i >= end) break;
        char c = s[i];
        if (c == '\0' || c == '<' || c == '&' || c == ' ' || c == '\r' || c == '\n' || c == '\t') break;
        if (c == ';') {
            semi = s + i;
            break;
        }
    }
    if (!semi) return '&';
    size_t len = (size_t)(semi - s);
    if (len == 0) return '&';
    if (len >= 2 && s[0] == '#') {
        *p = semi + 1;
        bool hex = (s[1] == 'x' || s[1] == 'X');
        const char *num_s = hex ? (s + 2) : (s + 1);
        if (num_s >= semi) return 0xFFFDU;
        uint64_t val = 0;
        for (const char *q = num_s; q < semi; ++q) {
            unsigned char ch = (unsigned char)*q;
            uint32_t digit = 0;
            if (ch >= '0' && ch <= '9') digit = (uint32_t)(ch - '0');
            else if (hex && ch >= 'a' && ch <= 'f') digit = 10U + (uint32_t)(ch - 'a');
            else if (hex && ch >= 'A' && ch <= 'F') digit = 10U + (uint32_t)(ch - 'A');
            else return 0xFFFDU;
            if (val <= 0x10FFFFULL) val = val * (hex ? 16ULL : 10ULL) + digit;
        }
        // 严格限定合法 Unicode 码点并过滤 UTF-16 代理区。
        // Clamp numeric entities strictly to valid Unicode scalar values (excluding surrogates).
        if (val == 0 || val > 0x10FFFFULL || (val >= 0xD800ULL && val <= 0xDFFFULL)) {
            return 0xFFFDU;
        }
        return (uint32_t)val;
    }
    uint32_t matched = 0U;
    if (html_entity_eq(s, len, "nbsp"))        matched = 0x00A0U;
    else if (html_entity_eq(s, len, "ldquo"))  matched = 0x201CU;
    else if (html_entity_eq(s, len, "rdquo"))  matched = 0x201DU;
    else if (html_entity_eq(s, len, "lsquo"))  matched = 0x2018U;
    else if (html_entity_eq(s, len, "rsquo"))  matched = 0x2019U;
    else if (html_entity_eq(s, len, "mdash"))  matched = 0x2014U;
    else if (html_entity_eq(s, len, "ndash"))  matched = 0x2013U;
    else if (html_entity_eq(s, len, "hellip")) matched = 0x2026U;
    else if (html_entity_eq(s, len, "middot")) matched = 0x00B7U;
    else if (html_entity_eq(s, len, "amp"))    matched = '&';
    else if (html_entity_eq(s, len, "lt"))     matched = '<';
    else if (html_entity_eq(s, len, "gt"))     matched = '>';
    else if (html_entity_eq(s, len, "quot"))   matched = '"';
    else if (html_entity_eq(s, len, "apos"))   matched = '\'';
    if (matched != 0U) {
        *p = semi + 1;
        return matched;
    }
    // 未知命名实体按 HTML5 规则保留原始字面文本，避免误吞或错配前缀。
    // Preserve unknown named entities verbatim per HTML5 instead of consuming or prefix-matching.
    return '&';
}

static bool extract_xml_tag_text_bounded(const char *xml, const char *limit,
                                         const char *open_pat, const char *close_pat,
                                         char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!xml || !open_pat || !close_pat) return false;
    size_t olen = strlen(open_pat);
    size_t clen = strlen(close_pat);
    if (olen == 0 || clen == 0) return false;

    const char *p = xml;
    const char *s = NULL;
    while (*p && (!limit || p < limit)) {
        if (strncasecmp(p, open_pat, olen) == 0) {
            char next_c = p[olen];
            if (next_c == '>' || next_c == '/' || isspace((unsigned char)next_c)) {
                const char *gt = strchr(p + olen, '>');
                if (!gt || (limit && gt >= limit)) return false;
                if (gt > p && *(gt - 1) == '/') {
                    p = gt + 1; // 跳过自闭合空标签 / Skip self-closing empty tag
                    continue;
                }
                s = gt + 1;
                break;
            }
        }
        p++;
    }
    if (!s) return false;

    const char *e = NULL;
    for (const char *q = s; *q && (!limit || q + clen <= limit); ++q) {
        if (strncasecmp(q, close_pat, clen) == 0) {
            e = q;
            break;
        }
    }
    if (!e || e <= s) return false;
    size_t pos = 0;
    while (s < e && pos + 4 < cap) {
        if (*s == '<') {
            while (s < e && *s != '>') s++;
            if (s < e) s++;
            continue;
        }
        if (*s == '&') {
            s++;
            uint32_t cp = decode_html_entity(&s, e);
            char u8[4];
            size_t n = pp_utf8_encode(cp, u8);
            memcpy(out + pos, u8, n);
            pos += n;
        } else {
            out[pos++] = *s++;
        }
    }
    while (pos > 0 && isspace((unsigned char)out[pos - 1])) pos--;
    out[pos] = '\0';
    size_t lead = 0;
    while (out[lead] && isspace((unsigned char)out[lead])) lead++;
    if (lead > 0) memmove(out, out + lead, pos - lead + 1);
    return out[0] != '\0';
}

static bool extract_xml_tag_text(const char *xml, const char *open_pat, const char *close_pat,
                                 char *out, size_t cap) {
    return extract_xml_tag_text_bounded(xml, NULL, open_pat, close_pat, out, cap);
}

static size_t base64_decode_buf(const char *src, size_t slen, uint8_t *dst, size_t dcap) {
    uint32_t acc = 0;
    int bits = 0;
    size_t out = 0;
    for (size_t i = 0; i < slen && out < dcap; ++i) {
        unsigned char c = (unsigned char)src[i];
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            dst[out++] = (uint8_t)((acc >> bits) & 0xFFU);
        }
    }
    return out;
}

/* ---- 通用 HTML / XHTML / FB2 语义块解析器 / Shared Markup Block Parser ---- */

static bool epub_probe_zip_image_dims(pp_book_doc_t *doc, uint16_t zip_idx,
                                      uint16_t *out_w, uint16_t *out_h) {
    if (zip_idx >= doc->zip_count) return false;
    const epub_zip_entry_t *ent = &doc->zip_entries[zip_idx];
#if LONG_MAX < UINT32_MAX
    if (ent->local_hdr_off > (uint32_t)LONG_MAX) return false;
#endif
    uint8_t lhdr[30];
    if (fseek(doc->fp, (long)ent->local_hdr_off, SEEK_SET) != 0 ||
        fread(lhdr, 1, 30, doc->fp) != 30) return false;
    if (le32(lhdr) != 0x04034B50U) return false;
    uint64_t data_off64 = (uint64_t)ent->local_hdr_off + 30ULL + le16(lhdr + 26) + le16(lhdr + 28);
    if (data_off64 > (uint64_t)LONG_MAX) return false;
    long data_off = (long)data_off64;

    // 扫描前 8KB 以穿透 JPEG EXIF/ICC APP 头定位真实 SOF 尺寸。
    // Probe up to 8 KB so JPEGs with EXIF/ICC APP segments still report true SOF dimensions.
    const size_t probe_cap = 8192U;
    uint8_t *hdr_sample = (uint8_t *)hal_psram_alloc(probe_cap);
    if (!hdr_sample) {
        *out_w = 480;
        *out_h = 280;
        return true;
    }

    if (ent->method == 0) {
        size_t rd = ent->uncomp_size < probe_cap ? ent->uncomp_size : probe_cap;
        bool ok = (fseek(doc->fp, data_off, SEEK_SET) == 0 &&
                   fread(hdr_sample, 1, rd, doc->fp) == rd &&
                   pp_image_probe_header(hdr_sample, rd, out_w, out_h));
        hal_psram_free(hdr_sample);
        if (ok) return true;
        *out_w = 480;
        *out_h = 280;
        return true;
    }

    const size_t comp_prefix_cap = 8192U;
    uint8_t *comp_prefix = (uint8_t *)hal_psram_alloc(comp_prefix_cap);
    if (!comp_prefix) {
        hal_psram_free(hdr_sample);
        *out_w = 480;
        *out_h = 280;
        return true;
    }
    size_t to_read = ent->comp_size < comp_prefix_cap ? ent->comp_size : comp_prefix_cap;
    if (fseek(doc->fp, data_off, SEEK_SET) != 0 ||
        fread(comp_prefix, 1, to_read, doc->fp) != to_read) {
        hal_psram_free(comp_prefix);
        hal_psram_free(hdr_sample);
        *out_w = 480;
        *out_h = 280;
        return true;
    }

#ifdef ESP_PLATFORM
    tinfl_decompressor *decomp = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
    if (decomp) {
        tinfl_init(decomp);
        size_t in_sz = to_read, out_sz = probe_cap;
        (void)tinfl_decompress(decomp, comp_prefix, &in_sz, hdr_sample, hdr_sample, &out_sz,
                               TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF | TINFL_FLAG_HAS_MORE_INPUT);
        hal_psram_free(decomp);
        if (out_sz >= 24 && pp_image_probe_header(hdr_sample, out_sz, out_w, out_h)) {
            hal_psram_free(comp_prefix);
            hal_psram_free(hdr_sample);
            return true;
        }
    }
    hal_psram_free(comp_prefix);
    hal_psram_free(hdr_sample);
#else
    hal_psram_free(comp_prefix);
    hal_psram_free(hdr_sample);
    if (ent->uncomp_size <= s_arenas->image_decode_cap) {
        size_t full_len = 0;
        if (epub_zip_extract_to(doc->fp, ent, s_arenas->image_decode_pool,
                                s_arenas->image_decode_cap, &full_len) && full_len >= 24) {
            if (pp_image_probe_header(s_arenas->image_decode_pool,
                                      full_len < probe_cap ? full_len : probe_cap, out_w, out_h)) {
                return true;
            }
        }
    }
#endif
    *out_w = 480;
    *out_h = 280;
    return true;
}

static int find_or_register_footnote_id(pp_book_doc_t *doc, const char *target_id) {
    if (!target_id || !target_id[0]) return -1;
    const char *hash = strchr(target_id, '#');
    const char *clean_id = hash ? (hash + 1) : target_id;
    if (!clean_id[0]) return -1;

    for (uint8_t i = 0; i < doc->footnote_count; ++i) {
        if (strcmp(doc->footnotes[i].id, clean_id) == 0) return (int)i;
    }
    if (doc->footnote_count >= PP_BOOK_MAX_FOOTNOTES) return -1;
    uint8_t idx = doc->footnote_count++;
    memset(&doc->footnotes[idx], 0, sizeof(doc->footnotes[idx]));
    strncpy(doc->footnotes[idx].id, clean_id, sizeof(doc->footnotes[idx].id) - 1);
    return (int)idx;
}

static void precollect_aside_footnotes(pp_book_doc_t *doc, const char *xhtml_buf) {
    const char *scan_fn = xhtml_buf;
    while ((scan_fn = strstr(scan_fn, "<aside")) != NULL) {
        const char *gt = strchr(scan_fn, '>');
        const char *end_aside = strstr(scan_fn, "</aside>");
        if (!gt || !end_aside || end_aside <= gt) break;
        char tag[256];
        size_t tl = (size_t)(gt - scan_fn + 1);
        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
        memcpy(tag, scan_fn, tl);
        tag[tl] = '\0';

        char id[32];
        if (xml_extract_attr(tag, "id", id, sizeof(id))) {
            int fid = find_or_register_footnote_id(doc, id);
            if (fid >= 0) {
                char *dst = doc->footnotes[fid].text;
                size_t pos = 0;
                const char *s = gt + 1;
                while (s < end_aside && pos + 4 < sizeof(doc->footnotes[fid].text)) {
                    if (*s == '<') {
                        while (s < end_aside && *s != '>') s++;
                        if (s < end_aside) s++;
                        continue;
                    }
                    if (*s == '&') {
                        s++;
                        uint32_t cp = decode_html_entity(&s, end_aside);
                        char u8[4];
                        size_t n = pp_utf8_encode(cp, u8);
                        memcpy(dst + pos, u8, n);
                        pos += n;
                    } else if (*s == '\r' || *s == '\n' || *s == '\t') {
                        if (pos > 0 && dst[pos - 1] != ' ') dst[pos++] = ' ';
                        s++;
                    } else {
                        dst[pos++] = *s++;
                    }
                }
                while (pos > 0 && dst[pos - 1] == ' ') pos--;
                dst[pos] = '\0';
                size_t lead = 0;
                while (dst[lead] == ' ') lead++;
                if (lead > 0) memmove(dst, dst + lead, pos - lead + 1);
            }
        }
        scan_fn = end_aside + 8;
    }
}

// HTML5 raw-text 结束标签大小写不敏感扫描（用于 <script> / <style>，免疫内部 '<' 比较运算符）。
// Case-insensitive raw-text closing tag scan for <script>/<style> immune to embedded '<' operators.
static const char *find_closing_raw_tag_ci(const char *p, const char *tag_name) {
    size_t nlen = strlen(tag_name);
    while (*p) {
        if (p[0] == '<' && p[1] == '/') {
            size_t k = 0;
            while (k < nlen && tolower((unsigned char)p[2 + k]) == (unsigned char)tag_name[k]) k++;
            if (k == nlen) {
                const char *q = p + 2 + nlen;
                while (*q && isspace((unsigned char)*q)) q++;
                if (*q == '>') return q + 1;
            }
        }
        p++;
    }
    return NULL;
}

// 在 EPUB 单 Spine 内匹配目录 #fragment 对应的元素 id/name，记录其落点块号。
// Match element id/name attributes against EPUB TOC #fragments on the active spine and record block index.
static void record_epub_tag_anchor(pp_book_doc_t *doc, const char *tag,
                                   const char *low_name, uint16_t blk_idx) {
    if (!doc || !doc->loading_spine_active || !doc->chapter_frag_off ||
        !doc->chapter_frag_block || !doc->chapter_frag_pool) {
        return;
    }
    char aid[96] = { 0 };
    bool got = xml_extract_attr(tag, "id", aid, sizeof(aid));
    if (!got && low_name && strcmp(low_name, "a") == 0) {
        got = xml_extract_attr(tag, "name", aid, sizeof(aid));
    }
    if (!got || !aid[0]) return;

    const uint32_t sp = doc->loading_spine;
    for (int i = 0; i < doc->chapter_count; ++i) {
        if (doc->chapters[i].offset_or_spine != sp) continue;
        uint32_t foff = doc->chapter_frag_off[i];
        if (foff == 0xFFFFFFFFU || doc->chapter_frag_block[i] != 0xFFFFU) continue;
        if (strcmp(doc->chapter_frag_pool + foff, aid) == 0) {
            doc->chapter_frag_block[i] = blk_idx;
        }
    }
}

static bool parse_markup_into_blocks(pp_book_doc_t *doc, const char *utf8_markup,
                                     const char *base_href, bool preserve_plain_newlines) {
    doc->block_count = 0;

    bool has_spine_frags = false;
    if (doc->fmt == PP_FMT_EPUB && doc->loading_spine_active &&
        doc->chapter_frag_off && doc->chapter_frag_block && doc->chapter_frag_pool) {
        for (int i = 0; i < doc->chapter_count; ++i) {
            if (doc->chapters[i].offset_or_spine == doc->loading_spine &&
                doc->chapter_frag_off[i] != 0xFFFFFFFFU) {
                doc->chapter_frag_block[i] = 0xFFFFU;
                has_spine_frags = true;
            }
        }
    }

    uint32_t *cp_arena = (uint32_t *)s_arenas->chapter_text_pool;
    size_t    cp_cap   = (s_arenas->chapter_text_cap - 8192U) / sizeof(uint32_t);
    pp_inline_fn_t *fn_arena = (pp_inline_fn_t *)(s_arenas->chapter_text_pool + s_arenas->chapter_text_cap - 8192U);
    size_t    fn_cap   = 8192U / sizeof(pp_inline_fn_t);
    size_t    cp_used  = 0;
    size_t    fn_used  = 0;

    int  skip_depth    = 0;
    int  quote_depth   = 0;
    bool in_svg        = false;
    bool in_figcaption = false;
    int32_t cap_owner_idx = -1;
    pp_block_kind_t cur_kind = PP_BLK_PARAGRAPH;
    size_t blk_cp_start = 0;
    size_t blk_fn_start = 0;
    int    active_fn_id = -1;
    uint16_t active_fn_cp0 = 0;

    const char *p = utf8_markup;
    while (*p && doc->block_count < EPUB_MAX_BLOCKS && cp_used + 8 < cp_cap) {
        if (*p == '<') {
            if (strncmp(p, "<!--", 4) == 0) {
                const char *ce = strstr(p + 4, "-->");
                if (!ce) break;
                p = ce + 3;
                continue;
            }
            const char *gt = strchr(p, '>');
            // 孤立 '<' 或纯文本中的数学比较（如 x < 5）当作普通字符输出，绝不截断或吞噬整章。
            // Treat unclosed '<' or plain-text comparisons (e.g. x < 5) as literal '<' instead of truncating.
            bool looks_like_tag = (gt != NULL) &&
                                  (p[1] == '/' || p[1] == '!' || p[1] == '?' || isalpha((unsigned char)p[1])) &&
                                  (!preserve_plain_newlines || (size_t)(gt - p) < 256U);
            if (!looks_like_tag) {
                if (skip_depth == 0 && !in_figcaption) {
                    cp_arena[cp_used++] = '<';
                }
                p++;
                continue;
            }
            // 基于原始标签末端检测自闭合 '/>'，避免超长标签截断后漏判。
            // Check self-closing '/>' on the original tag slice before truncating into tag[].
            bool raw_self_close = (gt > p + 1 && *(gt - 1) == '/');
            size_t tlen = (size_t)(gt - p + 1);
            char tag[1024];
            if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
            memcpy(tag, p, tlen);
            tag[tlen] = '\0';
            p = gt + 1;

            if (tag[1] == '!' || tag[1] == '?') continue;
            bool closing = (tag[1] == '/');
            const char *tname = closing ? (tag + 2) : (tag + 1);
            char low_name[32] = { 0 };
            for (size_t k = 0; k < sizeof(low_name) - 1 && tname[k] &&
                               !isspace((unsigned char)tname[k]) && tname[k] != '>' && tname[k] != '/'; ++k) {
                low_name[k] = (char)tolower((unsigned char)tname[k]);
            }

            // 跳过 script/style 的 HTML5 raw-text 区域，避免内部比较符号被误判为标签。
            // Skip script/style as HTML5 raw text so embedded comparison operators cannot be parsed as tags.
            if (!closing && !raw_self_close && (strcmp(low_name, "script") == 0 || strcmp(low_name, "style") == 0)) {
                const char *after_end = find_closing_raw_tag_ci(p, low_name);
                if (!after_end) break;
                p = after_end;
                continue;
            }

            if (strcmp(low_name, "head") == 0 || strcmp(low_name, "style") == 0 ||
                strcmp(low_name, "script") == 0 || strcmp(low_name, "aside") == 0 ||
                strcmp(low_name, "description") == 0 || strcmp(low_name, "binary") == 0) {
                // 使用嵌套深度计数，避免 <head><style>...</style><title>...</title></head> 提前退出跳过态。
                // Track nested skip depth so closing an inner <style> does not exit <head> prematurely.
                if (!raw_self_close) {
                    if (!closing) skip_depth++;
                    else if (skip_depth > 0) skip_depth--;
                }
                continue;
            }
            if (skip_depth > 0) continue;

            if (strcmp(low_name, "svg") == 0) { if (!raw_self_close) in_svg = !closing; continue; }
            if (strcmp(low_name, "figcaption") == 0) { if (!raw_self_close) in_figcaption = !closing; continue; }

            if (!closing && (strcmp(low_name, "img") == 0 || strcmp(low_name, "image") == 0)) {
                if (cp_used > blk_cp_start) {
                    pp_rich_block_t *b = doc_push_block(doc);
                    if (b) {
                        size_t fnc = fn_used - blk_fn_start;
                        if (fnc > 255U) fnc = 255U;
                        b->kind         = cur_kind;
                        b->codepoints   = cp_arena + blk_cp_start;
                        b->cp_count     = (uint32_t)(cp_used - blk_cp_start);
                        b->fn_refs      = fn_arena + blk_fn_start;
                        b->fn_ref_count = (uint8_t)fnc;
                    }
                    blk_cp_start = cp_used;
                    blk_fn_start = fn_used;
                    active_fn_id = -1;
                }
                if (has_spine_frags) record_epub_tag_anchor(doc, tag, low_name, doc->block_count);

                char src[256] = { 0 };
                if (!xml_extract_attr(tag, "src", src, sizeof(src))) {
                    if (!xml_extract_attr(tag, "href", src, sizeof(src))) {
                        xml_extract_attr(tag, "l:href", src, sizeof(src));
                    }
                }
                if (src[0] && doc->block_count < EPUB_MAX_BLOCKS) {
                    if (doc->fmt == PP_FMT_EPUB && base_href) {
                        char img_path[PP_MAX_PATH];
                        resolve_epub_rel_path(base_href, src, img_path, sizeof(img_path));
                        int iz = epub_zip_find_image_ht(doc->zip_entries, doc->zip_names, doc->zip_count,
                                                        doc->zip_ht, doc->zip_ht_mask, img_path);
                        if (iz >= 0) {
                            uint16_t iw = 400, ih = 240;
                            (void)epub_probe_zip_image_dims(doc, (uint16_t)iz, &iw, &ih);
                            pp_rich_block_t *ib = doc_push_block(doc);
                            if (ib) {
                                ib->kind           = PP_BLK_IMAGE;
                                ib->img_src_w      = iw;
                                ib->img_src_h      = ih;
                                ib->img_entry_idx  = (uint16_t)iz;
                                ib->img_full_bleed = in_svg;
                                xml_extract_attr(tag, "alt", ib->figcaption, sizeof(ib->figcaption));
                            }
                        }
                    } else if (doc->fmt == PP_FMT_FB2) {
                        const char *id = (src[0] == '#') ? (src + 1) : src;
                        for (uint8_t bi = 0; bi < doc->fb2_bin_count; ++bi) {
                            if (strcmp(doc->fb2_bins[bi].id, id) == 0) {
                                pp_rich_block_t *ib = doc_push_block(doc);
                                if (ib) {
                                    ib->kind          = PP_BLK_IMAGE;
                                    ib->img_src_w     = 420;
                                    ib->img_src_h     = 280;
                                    ib->img_entry_idx = (uint16_t)(0x8000U | bi);
                                }
                                break;
                            }
                        }
                    }
                }
                continue;
            }

            if (strcmp(low_name, "a") == 0) {
                if (!closing && has_spine_frags) {
                    record_epub_tag_anchor(doc, tag, low_name, doc->block_count);
                }
                if (raw_self_close) continue;
                if (!closing) {
                    char href[96] = { 0 }, etype[48] = { 0 }, cls[48] = { 0 };
                    if (!xml_extract_attr(tag, "href", href, sizeof(href))) {
                        xml_extract_attr(tag, "l:href", href, sizeof(href));
                    }
                    xml_extract_attr(tag, "epub:type", etype, sizeof(etype));
                    if (!etype[0]) xml_extract_attr(tag, "type", etype, sizeof(etype));
                    xml_extract_attr(tag, "class", cls, sizeof(cls));
                    if (strstr(etype, "note") || strstr(cls, "footnote") ||
                        strstr(cls, "duokan-footnote") || strchr(href, '#') != NULL) {
                        int fid = find_or_register_footnote_id(doc, href);
                        if (fid >= 0 && doc->footnotes[fid].text[0]) {
                            active_fn_id  = fid;
                            active_fn_cp0 = (uint16_t)(cp_used - blk_cp_start);
                        }
                    }
                } else if (active_fn_id >= 0) {
                    size_t blk_rel = cp_used - blk_cp_start;
                    if (blk_rel > active_fn_cp0) {
                        size_t len = blk_rel - active_fn_cp0;
                        if (len > 0 && len < 24U && fn_used < fn_cap && (fn_used - blk_fn_start) < 255U) {
                            fn_arena[fn_used++] = (pp_inline_fn_t){
                                .char_index  = active_fn_cp0,
                                .char_len    = (uint8_t)len,
                                .footnote_id = (uint8_t)active_fn_id,
                            };
                        }
                    }
                    active_fn_id = -1;
                }
                continue;
            }

            if (!closing && strcmp(low_name, "br") == 0) {
                if (cp_used > blk_cp_start) cp_arena[cp_used++] = '\n';
                continue;
            }
            if (!closing && (strcmp(low_name, "hr") == 0 ||
                             strcmp(low_name, "empty-line") == 0 ||
                             strcmp(low_name, "mbp:pagebreak") == 0)) {
                if (cp_used > blk_cp_start) {
                    pp_rich_block_t *b = doc_push_block(doc);
                    if (b) {
                        size_t fnc = fn_used - blk_fn_start;
                        if (fnc > 255U) fnc = 255U;
                        b->kind         = cur_kind;
                        b->codepoints   = cp_arena + blk_cp_start;
                        b->cp_count     = (uint32_t)(cp_used - blk_cp_start);
                        b->fn_refs      = fn_arena + blk_fn_start;
                        b->fn_ref_count = (uint8_t)fnc;
                    }
                    blk_cp_start = cp_used;
                    blk_fn_start = fn_used;
                    active_fn_id = -1;
                }
                if (has_spine_frags) record_epub_tag_anchor(doc, tag, low_name, doc->block_count);
                pp_rich_block_t *hb = doc_push_block(doc);
                if (hb) {
                    hb->kind = PP_BLK_HR;
                }
                continue;
            }

            bool is_heading_tag = (strcmp(low_name, "h1") == 0 || strcmp(low_name, "h2") == 0 ||
                                   strcmp(low_name, "h3") == 0 || strcmp(low_name, "h4") == 0 ||
                                   strcmp(low_name, "title") == 0 || strcmp(low_name, "subtitle") == 0);
            bool is_quote_tag   = (strcmp(low_name, "blockquote") == 0 ||
                                   strcmp(low_name, "epigraph") == 0 ||
                                   strcmp(low_name, "cite") == 0 ||
                                   strcmp(low_name, "poem") == 0);
            bool is_para_tag    = (strcmp(low_name, "p") == 0 || strcmp(low_name, "div") == 0 ||
                                   strcmp(low_name, "li") == 0 || strcmp(low_name, "v") == 0 ||
                                   strcmp(low_name, "text-author") == 0);

            if (is_heading_tag || is_quote_tag || is_para_tag) {
                if (active_fn_id >= 0) {
                    size_t blk_rel = cp_used - blk_cp_start;
                    if (blk_rel > active_fn_cp0 && (blk_rel - active_fn_cp0) < 24U &&
                        fn_used < fn_cap && (fn_used - blk_fn_start) < 255U) {
                        fn_arena[fn_used++] = (pp_inline_fn_t){
                            .char_index  = active_fn_cp0,
                            .char_len    = (uint8_t)(blk_rel - active_fn_cp0),
                            .footnote_id = (uint8_t)active_fn_id,
                        };
                    }
                    active_fn_id = -1;
                }
                if (cp_used > blk_cp_start) {
                    pp_rich_block_t *b = doc_push_block(doc);
                    if (b) {
                        size_t fnc = fn_used - blk_fn_start;
                        if (fnc > 255U) fnc = 255U;
                        b->kind         = cur_kind;
                        b->codepoints   = cp_arena + blk_cp_start;
                        b->cp_count     = (uint32_t)(cp_used - blk_cp_start);
                        b->fn_refs      = fn_arena + blk_fn_start;
                        b->fn_ref_count = (uint8_t)fnc;
                    }
                    blk_cp_start = cp_used;
                    blk_fn_start = fn_used;
                    active_fn_id = -1;
                }
                if (!closing && has_spine_frags) {
                    record_epub_tag_anchor(doc, tag, low_name, doc->block_count);
                }
                if (!raw_self_close) {
                    if (!closing) {
                        if (is_quote_tag) {
                            quote_depth++;
                            cur_kind = PP_BLK_QUOTE;
                        } else if (is_heading_tag) {
                            cur_kind = PP_BLK_HEADING;
                        } else if (cur_kind == PP_BLK_HEADING) {
                            cur_kind = (quote_depth > 0) ? PP_BLK_QUOTE : PP_BLK_PARAGRAPH;
                        }
                    } else {
                        if (is_quote_tag && quote_depth > 0) quote_depth--;
                        cur_kind = (quote_depth > 0) ? PP_BLK_QUOTE : PP_BLK_PARAGRAPH;
                    }
                }
            } else if (!closing && has_spine_frags) {
                record_epub_tag_anchor(doc, tag, low_name, doc->block_count);
            }
            continue;
        }

        if (skip_depth > 0) { p++; continue; }

        if (in_figcaption) {
            if (doc->block_count > 0 && doc->blocks[doc->block_count - 1].kind == PP_BLK_IMAGE) {
                int32_t img_idx = (int32_t)(doc->block_count - 1);
                char *cap = doc->blocks[img_idx].figcaption;
                if (cap_owner_idx != img_idx) {
                    cap[0] = '\0';
                    cap_owner_idx = img_idx;
                }
                size_t cl = strlen(cap);
                if (cl + 4 < sizeof(doc->blocks[0].figcaption)) {
                    uint32_t cp = (*p == '&') ? (p++, decode_html_entity(&p, NULL)) : pp_utf8_next(&p);
                    if (cp != '\r' && cp != '\n') {
                        char u8[4];
                        size_t n = pp_utf8_encode(cp, u8);
                        memcpy(cap + cl, u8, n);
                        cap[cl + n] = '\0';
                    }
                } else {
                    p++;
                }
            } else {
                p++;
            }
            continue;
        }

        uint32_t cp = 0;
        if (*p == '&') {
            p++;
            cp = decode_html_entity(&p, NULL);
        } else {
            cp = pp_utf8_next(&p);
        }
        if (!cp) break;

        if (cp == '\r') continue;
        if (cp == '\n') {
            if (preserve_plain_newlines) {
                if (cp_used > blk_cp_start) {
                    pp_rich_block_t *b = doc_push_block(doc);
                    if (b) {
                        size_t fnc = fn_used - blk_fn_start;
                        if (fnc > 255U) fnc = 255U;
                        b->kind         = cur_kind;
                        b->codepoints   = cp_arena + blk_cp_start;
                        b->cp_count     = (uint32_t)(cp_used - blk_cp_start);
                        b->fn_refs      = fn_arena + blk_fn_start;
                        b->fn_ref_count = (uint8_t)fnc;
                    }
                    blk_cp_start = cp_used;
                    blk_fn_start = fn_used;
                    active_fn_id = -1;
                }
                continue;
            }
            if (cp_used > blk_cp_start && cp_arena[cp_used - 1] != ' ' &&
                cp_arena[cp_used - 1] < 0x2E80U) {
                cp_arena[cp_used++] = ' ';
            }
            continue;
        }
        if (cp == '\t') {
            if (cp_used > blk_cp_start && cp_arena[cp_used - 1] != ' ') cp_arena[cp_used++] = ' ';
            continue;
        }
        cp_arena[cp_used++] = cp;
    }

    if (cp_used > blk_cp_start) {
        pp_rich_block_t *b = doc_push_block(doc);
        if (b) {
            size_t fnc = fn_used - blk_fn_start;
            if (fnc > 255U) fnc = 255U;
            b->kind         = cur_kind;
            b->codepoints   = cp_arena + blk_cp_start;
            b->cp_count     = (uint32_t)(cp_used - blk_cp_start);
            b->fn_refs      = fn_arena + blk_fn_start;
            b->fn_ref_count = (uint8_t)fnc;
        }
    }

    if (doc->block_count == 0) {
        static const uint32_t k_space = 0x3000U;
        pp_rich_block_t *b = doc_push_block(doc);
        if (b) {
            b->kind       = PP_BLK_PARAGRAPH;
            b->codepoints = &k_space;
            b->cp_count   = 1;
        }
    }
    if (has_spine_frags && doc->block_count > 0) {
        for (int i = 0; i < doc->chapter_count; ++i) {
            if (doc->chapters[i].offset_or_spine == doc->loading_spine &&
                doc->chapter_frag_block[i] != 0xFFFFU &&
                doc->chapter_frag_block[i] >= doc->block_count) {
                doc->chapter_frag_block[i] = (uint16_t)(doc->block_count - 1U);
            }
        }
    }
    return doc->block_count > 0;
}

/* ---- 1. EPUB OPF / NCX 骨架与单章加载 / EPUB Skeleton & Spine Loader ---- */

// 紧凑 12B OPF 清单项（较旧 72B 结构节省 6x PSRAM，ID 存入动态紧缩串池并以开放寻址表 O(1) 检索）。
// Compact 12-byte OPF manifest item (6x smaller than 72B fixed struct; IDs live in a flat pool with O(1) hash lookup).
typedef struct {
    uint32_t id_hash;
    uint32_t id_off;
    int16_t  zip_idx;
    uint8_t  is_image;
} opf_item_t;

static int opf_item_find_ht(const opf_item_t *items, const char *id_pool, size_t n_items,
                            const uint16_t *id_ht, uint32_t id_ht_mask,
                            const char *id, bool case_insensitive) {
    if (!items || !id_pool || !id || !id[0]) return -1;
    uint32_t h = fnv1a_lower(id);
    if (id_ht && id_ht_mask > 0U) {
        uint32_t slot = h & id_ht_mask;
        for (uint32_t probe = 0; probe <= id_ht_mask; ++probe) {
            uint16_t idx = id_ht[slot];
            if (idx == 0xFFFFU) return -1;
            if ((size_t)idx < n_items && items[idx].id_hash == h) {
                const char *cand = id_pool + items[idx].id_off;
                if (case_insensitive ? (strcasecmp(cand, id) == 0) : (strcmp(cand, id) == 0)) {
                    return (int)idx;
                }
            }
            slot = (slot + 1U) & id_ht_mask;
        }
        return -1;
    }
    for (size_t i = 0; i < n_items; ++i) {
        if (items[i].id_hash == h) {
            const char *cand = id_pool + items[i].id_off;
            if (case_insensitive ? (strcasecmp(cand, id) == 0) : (strcmp(cand, id) == 0)) {
                return (int)i;
            }
        }
    }
    return -1;
}

static bool epub_load_opf_xml_ht(FILE *fp, const epub_zip_entry_t *ents, const char *names, uint16_t zcount,
                                 const uint16_t *zip_ht, uint32_t zip_ht_mask,
                                 uint8_t *work_buf, size_t work_cap,
                                 char *out_opf_path, size_t opf_path_cap,
                                 uint8_t **out_xml_buf, size_t *out_opf_len, bool *out_heap) {
    *out_xml_buf = NULL;
    *out_heap    = false;
    int c_idx = epub_zip_find_ht(ents, names, zcount, zip_ht, zip_ht_mask, "META-INF/container.xml");
    if (c_idx < 0) return false;
    size_t clen = 0;
    if (!epub_zip_extract_to(fp, &ents[c_idx], work_buf, work_cap - 1, &clen)) return false;
    work_buf[clen] = '\0';

    const char *rf = (const char *)work_buf;
    char raw_opf[PP_MAX_PATH] = { 0 };
    bool got_opf = false;
    while ((rf = strstr(rf, "<rootfile")) != NULL) {
        if (rf[9] == ' ' || rf[9] == '\t' || rf[9] == '\r' || rf[9] == '\n') {
            if (xml_extract_attr(rf, "full-path", raw_opf, sizeof(raw_opf)) && raw_opf[0]) {
                got_opf = true;
                break;
            }
        }
        rf += 9;
    }
    if (!got_opf) return false;
    resolve_epub_rel_path("", raw_opf, out_opf_path, opf_path_cap);

    int opf_zidx = epub_zip_find_ht(ents, names, zcount, zip_ht, zip_ht_mask, out_opf_path);
    if (opf_zidx < 0) return false;
    uint8_t *opf_buf = epub_extract_text_buf(fp, &ents[opf_zidx], work_buf, work_cap,
                                             out_opf_len, out_heap);
    if (!opf_buf) return false;
    *out_xml_buf = opf_buf;
    return true;
}

static bool epub_load_opf_xml(FILE *fp, const epub_zip_entry_t *ents, const char *names, uint16_t zcount,
                              uint8_t *work_buf, size_t work_cap,
                              char *out_opf_path, size_t opf_path_cap,
                              uint8_t **out_xml_buf, size_t *out_opf_len, bool *out_heap) {
    return epub_load_opf_xml_ht(fp, ents, names, zcount, NULL, 0U,
                                work_buf, work_cap, out_opf_path, opf_path_cap,
                                out_xml_buf, out_opf_len, out_heap);
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        if (strncasecmp(p, needle, nl) == 0) return true;
    }
    return false;
}

static bool is_raster_image_media(const char *media, const char *href) {
    if (media && strncasecmp(media, "image/", 6) == 0) {
        return !contains_ci(media, "svg") && !contains_ci(media, "webp");
    }
    if (!href) return false;
    const char *dot = strrchr(href, '.');
    if (!dot) return false;
    return strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 ||
           strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".gif") == 0 ||
           strcasecmp(dot, ".bmp") == 0;
}

static int epub_find_cover_in_opf_xml(FILE *fp, const epub_zip_entry_t *ents, const char *names, uint16_t zcount,
                                      const uint16_t *zip_ht, uint32_t zip_ht_mask,
                                      const char *opf_path, const char *xml,
                                      const opf_item_t *items, const char *id_pool, size_t n_items,
                                      const uint16_t *id_ht, uint32_t id_ht_mask,
                                      int32_t prop_cover_zidx, int32_t heuristic_cover_zidx,
                                      int32_t first_spine_zidx) {
    if (prop_cover_zidx >= 0) return (int)prop_cover_zidx;

    // EPUB 2 标准：<meta name="cover" content="cover-id"/>（兼容属性任意顺序，且仅扫描头部 metadata 区）
    // EPUB 2 standard: <meta name="cover" content="cover-id"/> (attribute-order agnostic, bounded to metadata).
    const char *meta_end = strstr(xml, "</metadata>");
    if (!meta_end) meta_end = strstr(xml, "</opf:metadata>");
    const char *mp = xml;
    while ((mp = strstr(mp, "<meta")) != NULL && (!meta_end || mp < meta_end)) {
        if (mp[5] != ' ' && mp[5] != '\t' && mp[5] != '\r' && mp[5] != '\n') { mp += 5; continue; }
        const char *end = strchr(mp, '>');
        if (!end) break;
        size_t tl = (size_t)(end - mp + 1);
        char tag[384];
        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
        memcpy(tag, mp, tl);
        tag[tl] = '\0';
        char mname[32] = { 0 }, mcont[192] = { 0 };
        if (xml_extract_attr(tag, "name", mname, sizeof(mname)) &&
            strcasecmp(mname, "cover") == 0 &&
            xml_extract_attr(tag, "content", mcont, sizeof(mcont)) && mcont[0]) {
            int mi = opf_item_find_ht(items, id_pool, n_items, id_ht, id_ht_mask, mcont, true);
            if (mi >= 0 && items[mi].is_image && items[mi].zip_idx >= 0) {
                return (int)items[mi].zip_idx;
            }
            // 部分 EPUB 在 content 中直接写了封面路径
            char resolved[PP_MAX_PATH];
            resolve_epub_rel_path(opf_path, mcont, resolved, sizeof(resolved));
            int iz = epub_zip_find_image_ht(ents, names, zcount, zip_ht, zip_ht_mask, resolved);
            if (iz >= 0 && is_raster_image_media(NULL, zip_entry_name(names, &ents[iz]))) return iz;
        }
        mp = end + 1;
    }

    if (heuristic_cover_zidx >= 0) return (int)heuristic_cover_zidx;

    // 兜底：若第 0 章文件名含 cover / titlepage，提取其中首张内嵌图片作为封面。
    // Fallback: if spine[0] looks like a cover/titlepage XHTML, extract its first <img>/<image>.
    if (first_spine_zidx >= 0 && first_spine_zidx < (int32_t)zcount) {
        const char *sp0_name = zip_entry_name(names, &ents[first_spine_zidx]);
        if (contains_ci(sp0_name, "cover") || contains_ci(sp0_name, "title")) {
            size_t xlen = 0;
            bool xheap = false;
            uint8_t *xbuf = epub_extract_text_buf_ex(fp, &ents[first_spine_zidx],
                                                     s_arenas->epub_inflate_pool, s_arenas->epub_inflate_cap,
                                                     true, &xlen, &xheap);
            int found = -1;
            if (xbuf) {
                const char *q = (const char *)xbuf;
                while ((q = strchr(q, '<')) != NULL) {
                    if (strncasecmp(q, "<img", 4) == 0 || strncasecmp(q, "<image", 6) == 0) {
                        const char *gt = strchr(q, '>');
                        if (!gt) break;
                        size_t tl = (size_t)(gt - q + 1);
                        char tag[512];
                        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
                        memcpy(tag, q, tl);
                        tag[tl] = '\0';
                        char src[256] = { 0 };
                        if (xml_extract_attr(tag, "src", src, sizeof(src)) ||
                            xml_extract_attr(tag, "href", src, sizeof(src))) {
                            char resolved[PP_MAX_PATH];
                            resolve_epub_rel_path(sp0_name, src, resolved, sizeof(resolved));
                            int iz = epub_zip_find_image_ht(ents, names, zcount, zip_ht, zip_ht_mask, resolved);
                            if (iz >= 0 && is_raster_image_media(NULL, zip_entry_name(names, &ents[iz]))) {
                                found = iz;
                                break;
                            }
                        }
                        q = gt + 1;
                    } else {
                        q++;
                    }
                }
                if (xheap) hal_psram_free(xbuf);
            }
            if (found >= 0) return found;
        }
    }
    return -1;
}

// 在 [cur, end) 内前向查找指定起始标签，自动跳过 XML 注释并校验标签名边界。
// Find opening tag `pat` within [cur, end), skipping XML comments and verifying tag-name boundaries.
static const char *find_xml_tag_skip_comments(const char *cur, const char *end,
                                              const char *pat, size_t pat_len) {
    if (!cur || !pat || pat_len == 0U) return NULL;
    const char *p = cur;
    while (*p && (!end || p + pat_len <= end)) {
        const char *lt = strchr(p, '<');
        if (!lt || (end && lt + pat_len > end)) return NULL;
        if (strncmp(lt, "<!--", 4) == 0) {
            const char *ce = strstr(lt + 4, "-->");
            if (!ce || (end && ce + 3 > end)) return NULL;
            p = ce + 3;
            continue;
        }
        if (memcmp(lt, pat, pat_len) == 0) {
            char next_c = lt[pat_len];
            if (next_c == '>' || next_c == '/' ||
                next_c == ' ' || next_c == '\t' || next_c == '\r' || next_c == '\n') {
                return lt;
            }
        }
        p = lt + 1;
    }
    return NULL;
}

static bool epub_mount_structure(pp_book_doc_t *doc) {
    if (!epub_zip_parse_cd(doc->fp, doc->file_size, &doc->zip_entries, &doc->zip_names, &doc->zip_count)) {
        return false;
    }
    doc->zip_ht = epub_zip_build_ht(doc->zip_entries, doc->zip_count, &doc->zip_ht_mask);
    // 挂载阶段尚未载入正文章节，优先复用更大的 512KB chapter_text_pool 承接 OPF/NCX，减少大书堆分配。
    // During mount, chapter_text_pool (512KB) is idle — use it for OPF/NCX to avoid heap spikes on large EPUBs.
    uint8_t *work = (s_arenas->chapter_text_pool && s_arenas->chapter_text_cap > s_arenas->epub_inflate_cap)
        ? s_arenas->chapter_text_pool
        : s_arenas->epub_inflate_pool;
    size_t   wcap = (work == s_arenas->chapter_text_pool)
        ? s_arenas->chapter_text_cap
        : s_arenas->epub_inflate_cap;
    if (work == s_arenas->chapter_text_pool) {
        s_chapter_pool_gen++;
    }

    char opf_path[PP_MAX_PATH];
    uint8_t *opf_buf = NULL;
    size_t opf_len = 0;
    bool opf_heap = false;
    if (!epub_load_opf_xml_ht(doc->fp, doc->zip_entries, doc->zip_names, doc->zip_count,
                              doc->zip_ht, doc->zip_ht_mask,
                              work, wcap, opf_path, sizeof(opf_path),
                              &opf_buf, &opf_len, &opf_heap)) {
        return false;
    }
    const char *xml = (const char *)opf_buf;

    // 仅提取作者用于可选元数据，严格限制在 </metadata> 内，保留 doc->title 为干净文件名。
    // Keep doc->title as clean filename; extract author strictly within </metadata>.
    const char *meta_end = strstr(xml, "</metadata>");
    if (!meta_end) meta_end = strstr(xml, "</opf:metadata>");
    extract_xml_tag_text_bounded(xml, meta_end, "<dc:creator", "</dc:creator>",
                                 doc->author, sizeof(doc->author) - 1);

    size_t max_items = (size_t)doc->zip_count + 64U;
    if (max_items > EPUB_MAX_ZIP_ENTRIES) max_items = EPUB_MAX_ZIP_ENTRIES;
    opf_item_t *items = (opf_item_t *)hal_psram_alloc(max_items * sizeof(opf_item_t));
    size_t id_pool_cap = 16384U;
    size_t id_pool_used = 0U;
    char *id_pool = (char *)hal_psram_alloc(id_pool_cap);
    if (!items || !id_pool) {
        if (items) hal_psram_free(items);
        if (id_pool) hal_psram_free(id_pool);
        if (opf_heap) hal_psram_free(opf_buf);
        return false;
    }
    size_t n_items = 0;
    char ncx_href[PP_MAX_PATH * 2] = { 0 };
    char nav_href[PP_MAX_PATH * 2] = { 0 };
    int32_t prop_cover_zidx = -1;
    int32_t heuristic_cover_zidx = -1;
    int32_t spine_toc_zidx = -1;

    const char *p = xml;
    uint32_t item_scan = 0U;
    while ((p = strchr(p, '<')) != NULL && n_items < max_items) {
        if ((++item_scan & 255U) == 0U) hal_yield();
        if (strncmp(p, "<!--", 4) == 0) {
            const char *ce = strstr(p + 4, "-->");
            if (!ce) break;
            p = ce + 3;
            continue;
        }
        const char *tag_s = p + 1;
        if (strncasecmp(tag_s, "opf:", 4) == 0) tag_s += 4;
        if (strncasecmp(tag_s, "item", 4) == 0 &&
            (tag_s[4] == ' ' || tag_s[4] == '\t' || tag_s[4] == '\r' || tag_s[4] == '\n')) {
            const char *end = strchr(tag_s, '>');
            if (!end) break;
            size_t tlen = (size_t)(end - p + 1);
            char tag[768];
            if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
            memcpy(tag, p, tlen);
            tag[tlen] = '\0';

            char id[64] = { 0 }, href[PP_MAX_PATH * 2] = { 0 }, media[64] = { 0 }, props[96] = { 0 };
            if (xml_extract_attr(tag, "id", id, sizeof(id)) &&
                xml_extract_attr(tag, "href", href, sizeof(href))) {
                xml_extract_attr(tag, "media-type", media, sizeof(media));
                xml_extract_attr(tag, "properties", props, sizeof(props));
                bool is_img = is_raster_image_media(media, href);

                int zidx = epub_resolve_zip_idx(doc, opf_path, href, is_img);

                size_t id_len = strlen(id);
                if (id_pool_used + id_len + 1U > id_pool_cap) {
                    size_t next_cap = id_pool_cap * 2U;
                    while (next_cap < id_pool_used + id_len + 1U) next_cap *= 2U;
                    if (next_cap <= 1024U * 1024U) {
                        char *np = (char *)hal_psram_alloc(next_cap);
                        if (np) {
                            memcpy(np, id_pool, id_pool_used);
                            hal_psram_free(id_pool);
                            id_pool     = np;
                            id_pool_cap = next_cap;
                        }
                    }
                }
                if (id_pool_used + id_len + 1U <= id_pool_cap) {
                    items[n_items].id_hash  = fnv1a_lower(id);
                    items[n_items].id_off   = (uint32_t)id_pool_used;
                    items[n_items].zip_idx  = (zidx >= 0 && zidx < 32767) ? (int16_t)zidx : -1;
                    items[n_items].is_image = is_img ? 1U : 0U;
                    memcpy(id_pool + id_pool_used, id, id_len + 1U);
                    id_pool_used += id_len + 1U;
                    n_items++;
                }

                if (contains_ci(media, "dtbncx")) {
                    strncpy(ncx_href, href, sizeof(ncx_href) - 1);
                }
                if (contains_ci(props, "nav") && !nav_href[0]) {
                    strncpy(nav_href, href, sizeof(nav_href) - 1);
                }
                if (is_img && zidx >= 0) {
                    if (contains_ci(props, "cover-image") && prop_cover_zidx < 0) {
                        prop_cover_zidx = zidx;
                    } else if (heuristic_cover_zidx < 0 &&
                               (contains_ci(id, "cover") || contains_ci(href, "cover"))) {
                        heuristic_cover_zidx = zidx;
                    }
                }
            }
            p = end + 1;
            continue;
        }
        p++;
    }

    // 为 OPF manifest item IDs 建 O(1) 开放寻址哈希表，避免大书 <spine> 2048×16384 线性扫描触发 10s 看门狗重启。
    // Build an O(1) open-addressing hash table over manifest IDs so <spine> parsing never triggers 10s TWDT panics.
    uint16_t *id_ht = NULL;
    uint32_t  id_ht_mask = 0U;
    if (n_items > 0U && n_items < 0xFFFFU) {
        uint32_t ht_cap = 16U;
        while (ht_cap < (uint32_t)n_items * 2U && ht_cap < 65536U) ht_cap <<= 1;
        id_ht = (uint16_t *)hal_psram_alloc((size_t)ht_cap * sizeof(uint16_t));
        if (id_ht) {
            memset(id_ht, 0xFF, (size_t)ht_cap * sizeof(uint16_t));
            id_ht_mask = ht_cap - 1U;
            for (size_t i = 0; i < n_items; ++i) {
                uint32_t slot = items[i].id_hash & id_ht_mask;
                while (id_ht[slot] != 0xFFFFU) slot = (slot + 1U) & id_ht_mask;
                id_ht[slot] = (uint16_t)i;
            }
        }
    }

    // 解析 <spine>（通过 O(1) 哈希表检索 idref，直接取出已解析的 zip_idx）
    // Parse <spine> via O(1) idref hash lookup to populate spine_zip_idx.
    p = xml;
    doc->spine_count = 0;
    uint32_t spine_scan = 0U;
    while ((p = strchr(p, '<')) != NULL && doc->spine_count < EPUB_MAX_SPINE) {
        if ((++spine_scan & 255U) == 0U) hal_yield();
        if (strncmp(p, "<!--", 4) == 0) {
            const char *ce = strstr(p + 4, "-->");
            if (!ce) break;
            p = ce + 3;
            continue;
        }
        const char *tag_s = p + 1;
        if (strncasecmp(tag_s, "opf:", 4) == 0) tag_s += 4;
        if (spine_toc_zidx < 0 && strncasecmp(tag_s, "spine", 5) == 0 &&
            (tag_s[5] == ' ' || tag_s[5] == '\t' || tag_s[5] == '\r' || tag_s[5] == '\n')) {
            const char *end = strchr(tag_s, '>');
            if (end) {
                size_t tlen = (size_t)(end - p + 1);
                char tag[256];
                if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
                memcpy(tag, p, tlen);
                tag[tlen] = '\0';
                char toc_id[64] = { 0 };
                if (xml_extract_attr(tag, "toc", toc_id, sizeof(toc_id)) && toc_id[0]) {
                    int ti = opf_item_find_ht(items, id_pool, n_items, id_ht, id_ht_mask, toc_id, false);
                    if (ti >= 0 && items[ti].zip_idx >= 0) {
                        spine_toc_zidx = items[ti].zip_idx;
                    }
                }
            }
        }
        if (strncasecmp(tag_s, "itemref", 7) == 0 &&
            (tag_s[7] == ' ' || tag_s[7] == '\t' || tag_s[7] == '\r' || tag_s[7] == '\n')) {
            const char *end = strchr(tag_s, '>');
            if (!end) break;
            size_t tlen = (size_t)(end - p + 1);
            char tag[256];
            if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
            memcpy(tag, p, tlen);
            tag[tlen] = '\0';

            char idref[64];
            if (xml_extract_attr(tag, "idref", idref, sizeof(idref))) {
                int ii = opf_item_find_ht(items, id_pool, n_items, id_ht, id_ht_mask, idref, false);
                if (ii >= 0 && items[ii].zip_idx >= 0) {
                    doc->spine_zip_idx[doc->spine_count++] = (uint16_t)items[ii].zip_idx;
                }
            }
            p = end + 1;
            continue;
        }
        p++;
    }

    int32_t first_spine_zidx = (doc->spine_count > 0) ? (int32_t)doc->spine_zip_idx[0] : -1;
    doc->cover_zip_idx = epub_find_cover_in_opf_xml(doc->fp, doc->zip_entries, doc->zip_names, doc->zip_count,
                                                    doc->zip_ht, doc->zip_ht_mask,
                                                    opf_path, xml, items, id_pool, n_items,
                                                    id_ht, id_ht_mask,
                                                    prop_cover_zidx, heuristic_cover_zidx,
                                                    first_spine_zidx);
    if (id_ht) hal_psram_free(id_ht);
    hal_psram_free(items);
    hal_psram_free(id_pool);
    if (opf_heap) hal_psram_free(opf_buf);
    if (doc->spine_count == 0) return false;

    // 建 zip_idx -> spine_idx 反向查表，目录解析 O(1) 定位章节，杜绝大书 512×2048 嵌套扫描。
    // Build zip_idx -> spine_idx lookup map so TOC resolution is O(1) instead of O(chapters * spine).
    int16_t *zip_to_spine = (int16_t *)hal_psram_alloc((size_t)doc->zip_count * sizeof(int16_t));
    if (zip_to_spine) {
        for (uint16_t i = 0; i < doc->zip_count; ++i) zip_to_spine[i] = -1;
        for (uint16_t s = 0; s < doc->spine_count; ++s) {
            uint16_t zi = doc->spine_zip_idx[s];
            if (zi < doc->zip_count && zip_to_spine[zi] < 0) zip_to_spine[zi] = (int16_t)s;
        }
    }

    doc_reset_chapters(doc);
    int ncx_zidx = -1;
    char ncx_full[PP_MAX_PATH] = { 0 };
    if (ncx_href[0]) {
        ncx_zidx = epub_resolve_zip_idx(doc, opf_path, ncx_href, false);
        if (ncx_zidx >= 0) {
            snprintf(ncx_full, sizeof(ncx_full), "%s",
                     zip_entry_name(doc->zip_names, &doc->zip_entries[ncx_zidx]));
        }
    }
    if (ncx_zidx < 0 && spine_toc_zidx >= 0 && spine_toc_zidx < (int32_t)doc->zip_count) {
        ncx_zidx = (int)spine_toc_zidx;
        snprintf(ncx_full, sizeof(ncx_full), "%s",
                 zip_entry_name(doc->zip_names, &doc->zip_entries[ncx_zidx]));
    }
    if (ncx_zidx >= 0) {
        size_t nlen = 0;
        bool nheap = false;
        uint8_t *nbuf = epub_extract_text_buf(doc->fp, &doc->zip_entries[ncx_zidx],
                                              work, wcap, &nlen, &nheap);
        if (nbuf) {
            // 先单次探测是否使用 ncx: 命名空间，并将 <content> 严格限制在 [np, next_np) 区间，
            // 跳过 XML 注释并消除每个 navPoint 重复 3 次全文件 strstr。
            // Detect ncx: namespace once up-front, skip XML comments, and bound <content> to [np, next_np).
            const char *nbuf_end = (const char *)nbuf + nlen;
            const bool use_ns = (find_xml_tag_skip_comments((const char *)nbuf, nbuf_end, "<navPoint", 9U) == NULL) &&
                                (find_xml_tag_skip_comments((const char *)nbuf, nbuf_end, "<ncx:navPoint", 13U) != NULL);
            const char *np_tag   = use_ns ? "<ncx:navPoint" : "<navPoint";
            const size_t np_tlen = use_ns ? 13U : 9U;
            const char *txt_open = use_ns ? "<ncx:text" : "<text";
            const char *txt_cls  = use_ns ? "</ncx:text>" : "</text>";
            const char *cnt_tag  = use_ns ? "<ncx:content" : "<content";
            const size_t cnt_len = use_ns ? 12U : 8U;

            const char *np = find_xml_tag_skip_comments((const char *)nbuf, nbuf_end, np_tag, np_tlen);
            while (np && doc->chapter_count < PP_BOOK_MAX_CHAPTERS) {
                const char *next_np = find_xml_tag_skip_comments(np + np_tlen, nbuf_end, np_tag, np_tlen);
                const char *c_lim   = next_np ? next_np : nbuf_end;

                char label[PP_MAX_NAME] = { 0 };
                extract_xml_tag_text_bounded(np, c_lim, txt_open, txt_cls, label, sizeof(label));

                const char *c_tag = find_xml_tag_skip_comments(np + np_tlen, c_lim, cnt_tag, cnt_len);
                if (c_tag) {
                    const char *ce = strchr(c_tag, '>');
                    if (ce && ce < c_lim) {
                        char tag[768];
                        size_t tl = (size_t)(ce - c_tag + 1);
                        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
                        memcpy(tag, c_tag, tl);
                        tag[tl] = '\0';
                        char src[PP_MAX_PATH * 2];
                        if (xml_extract_attr(tag, "src", src, sizeof(src))) {
                            int tz = epub_resolve_zip_idx(doc, ncx_full, src, false);
                            int sp = -1;
                            if (tz >= 0 && zip_to_spine) {
                                sp = zip_to_spine[tz];
                            } else if (tz >= 0) {
                                for (uint16_t s = 0; s < doc->spine_count; ++s) {
                                    if ((int)doc->spine_zip_idx[s] == tz) { sp = (int)s; break; }
                                }
                            }
                            if (sp >= 0) {
                                int ci = doc->chapter_count;
                                pp_chapter_entry_t *ce_out = doc_push_chapter(doc);
                                if (!ce_out) break;
                                snprintf(ce_out->title, sizeof(ce_out->title), "%s",
                                         label[0] ? label : "章节");
                                ce_out->offset_or_spine = (uint32_t)sp;
                                ce_out->pct_mark = (uint8_t)(((uint32_t)sp * 100U) / doc->spine_count);
                                char frag[96] = { 0 };
                                extract_epub_fragment(src, frag, sizeof(frag));
                                if (frag[0]) doc_set_chapter_fragment(doc, ci, frag);
                            }
                        }
                    }
                }
                if ((doc->chapter_count & 63) == 0) hal_yield();
                np = next_np;
            }
            if (nheap) hal_psram_free(nbuf);
        }
    }

    // EPUB 3 nav.xhtml 目录兜底（当 NCX 缺失或仅含 1 条占位项且全书多章时接管，优先匹配 epub:type="toc" 且严格止于 </nav>）
    // EPUB 3 nav.xhtml TOC fallback: used when NCX is absent or a 1-entry stub on multi-spine books; bound to </nav>.
    if (nav_href[0] && (doc->chapter_count == 0 || (doc->chapter_count == 1 && doc->spine_count > 2))) {
        bool had_stub = (doc->chapter_count == 1);
        pp_chapter_entry_t stub_entry;
        char stub_frag[96] = { 0 };
        if (had_stub) {
            stub_entry = doc->chapters[0];
            if (doc->chapter_frag_off && doc->chapter_frag_pool &&
                doc->chapter_frag_off[0] != 0xFFFFFFFFU) {
                snprintf(stub_frag, sizeof(stub_frag), "%s",
                         doc->chapter_frag_pool + doc->chapter_frag_off[0]);
            }
        }
        int nz = epub_resolve_zip_idx(doc, opf_path, nav_href, false);
        char nav_full[PP_MAX_PATH] = { 0 };
        if (nz >= 0) {
            snprintf(nav_full, sizeof(nav_full), "%s",
                     zip_entry_name(doc->zip_names, &doc->zip_entries[nz]));
        }
        size_t nlen = 0;
        bool nheap = false;
        uint8_t *nbuf = (nz >= 0) ? epub_extract_text_buf(doc->fp, &doc->zip_entries[nz],
                                                          work, wcap, &nlen, &nheap) : NULL;
        if (nbuf) {
            doc_reset_chapters(doc);
            const char *nbuf_end = (const char *)nbuf + nlen;
            const char *toc_start = NULL;
            const char *first_nav = NULL;
            const char *scan = (const char *)nbuf;
            while ((scan = find_xml_tag_skip_comments(scan, nbuf_end, "<nav", 4U)) != NULL) {
                if (!first_nav) first_nav = scan;
                const char *gt = strchr(scan, '>');
                if (!gt) break;
                char ntag[256];
                size_t nl = (size_t)(gt - scan + 1);
                if (nl >= sizeof(ntag)) nl = sizeof(ntag) - 1;
                memcpy(ntag, scan, nl);
                ntag[nl] = '\0';
                char ntype[64] = { 0 };
                if ((xml_extract_attr(ntag, "epub:type", ntype, sizeof(ntype)) ||
                     xml_extract_attr(ntag, "type", ntype, sizeof(ntype)) ||
                     xml_extract_attr(ntag, "role", ntype, sizeof(ntype))) &&
                    contains_ci(ntype, "toc")) {
                    toc_start = scan;
                    break;
                }
                scan = gt + 1;
            }
            const char *np = toc_start ? toc_start : (first_nav ? first_nav : (const char *)nbuf);
            const char *nav_end = strstr(np, "</nav>");
            const char *a_lim = nav_end ? nav_end : nbuf_end;
            while ((np = find_xml_tag_skip_comments(np, a_lim, "<a", 2U)) != NULL &&
                   doc->chapter_count < PP_BOOK_MAX_CHAPTERS) {
                if ((doc->chapter_count & 63) == 0) hal_yield();
                const char *gt = strchr(np, '>');
                const char *ae = gt ? strstr(gt + 1, "</a>") : NULL;
                if (!gt || !ae || ae > a_lim) break;
                size_t tl = (size_t)(gt - np + 1);
                char tag[768];
                if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
                memcpy(tag, np, tl);
                tag[tl] = '\0';
                char href[PP_MAX_PATH * 2] = { 0 };
                if (xml_extract_attr(tag, "href", href, sizeof(href))) {
                    int tz = epub_resolve_zip_idx(doc, nav_full, href, false);
                    int sp = -1;
                    if (tz >= 0 && zip_to_spine) {
                        sp = zip_to_spine[tz];
                    } else if (tz >= 0) {
                        for (uint16_t s = 0; s < doc->spine_count; ++s) {
                            if ((int)doc->spine_zip_idx[s] == tz) { sp = (int)s; break; }
                        }
                    }
                    if (sp >= 0) {
                        char label[PP_MAX_NAME] = { 0 };
                        extract_xml_tag_text_bounded(np, ae + 4, "<a", "</a>", label, sizeof(label));
                        int ci = doc->chapter_count;
                        pp_chapter_entry_t *ce_out = doc_push_chapter(doc);
                        if (!ce_out) break;
                        snprintf(ce_out->title, sizeof(ce_out->title), "%s", label[0] ? label : "章节");
                        ce_out->offset_or_spine = (uint32_t)sp;
                        ce_out->pct_mark = (uint8_t)(((uint32_t)sp * 100U) / doc->spine_count);
                        char frag[96] = { 0 };
                        extract_epub_fragment(href, frag, sizeof(frag));
                        if (frag[0]) doc_set_chapter_fragment(doc, ci, frag);
                    }
                }
                np = ae + 4;
            }
            if (nheap) hal_psram_free(nbuf);
            if (had_stub && doc->chapter_count <= 1) {
                doc_reset_chapters(doc);
                pp_chapter_entry_t *ce_out = doc_push_chapter(doc);
                if (ce_out) {
                    *ce_out = stub_entry;
                    if (stub_frag[0]) doc_set_chapter_fragment(doc, 0, stub_frag);
                }
            }
        }
    }

    if (zip_to_spine) hal_psram_free(zip_to_spine);

    if (doc->chapter_count == 0) {
        for (uint16_t s = 0; s < doc->spine_count && doc->chapter_count < PP_BOOK_MAX_CHAPTERS; ++s) {
            pp_chapter_entry_t *ce = doc_push_chapter(doc);
            if (!ce) break;
            snprintf(ce->title, sizeof(ce->title), "第 %u 节", (unsigned)(s + 1));
            ce->offset_or_spine = s;
            ce->pct_mark = (uint8_t)(((uint32_t)s * 100U) / doc->spine_count);
        }
    }
    return true;
}

static bool epub_load_spine(pp_book_doc_t *doc, uint16_t spine_idx) {
    const epub_zip_entry_t *ent = &doc->zip_entries[doc->spine_zip_idx[spine_idx]];
    // 先预留初始块数组（128 块 ≈ 24KB），防止随后申请大章临时 xhtml_buf 耗尽最后余量导致 doc_push_block 失败。
    // Pre-allocate the initial block array (~24KB) before any large temporary xhtml_buf so doc_push_block isn't starved.
    if (!doc->blocks) {
        doc->blocks = (pp_rich_block_t *)hal_psram_alloc(128U * sizeof(pp_rich_block_t));
        if (doc->blocks) doc->block_cap = 128U;
    }
    size_t xlen = 0;
    bool xheap = false;
    uint8_t *xhtml_buf = epub_extract_text_buf_ex(doc->fp, ent,
                                                  s_arenas->epub_inflate_pool,
                                                  s_arenas->epub_inflate_cap,
                                                  true, &xlen, &xheap);
    if (!xhtml_buf) {
        return false;
    }
    doc->footnote_count       = 0;
    doc->loading_spine        = spine_idx;
    doc->loading_spine_active = true;
    precollect_aside_footnotes(doc, (const char *)xhtml_buf);
    bool ok = parse_markup_into_blocks(doc, (const char *)xhtml_buf,
                                       zip_entry_name(doc->zip_names, ent), false);
    if (xheap) hal_psram_free(xhtml_buf);
    if (!ok && xheap) {
        // 堆上超大章节解压挤占块数组增长时，释放堆缓冲并回退到 384KB 静态池前缀解析。
        // If a large heap XHTML buffer starved block growth, release it and retry with static pool prefix.
        size_t got = 0;
        if (epub_zip_extract_ex(doc->fp, ent, s_arenas->epub_inflate_pool,
                                s_arenas->epub_inflate_cap - 1U, true, &got)) {
            s_arenas->epub_inflate_pool[got] = '\0';
            doc->footnote_count = 0;
            precollect_aside_footnotes(doc, (const char *)s_arenas->epub_inflate_pool);
            ok = parse_markup_into_blocks(doc, (const char *)s_arenas->epub_inflate_pool,
                                          zip_entry_name(doc->zip_names, ent), false);
        }
    }
    doc->loading_spine_active = false;
    return ok;
}

/* ---- 2. CBZ 漫画归档（自然文件名排序 + 独页插画流） / CBZ Comic Archive ---- */

static bool is_comic_image_name(const char *name) {
    if (!name || name[0] == '.' || strstr(name, "__MACOSX") != NULL) return false;
    const char *slash = strrchr(name, '/');
    const char *base  = slash ? (slash + 1) : name;
    if (!base[0] || base[0] == '.') return false;
    const char *ext = strrchr(base, '.');
    if (!ext) return false;
    return strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0 ||
           strcasecmp(ext, ".png") == 0 || strcasecmp(ext, ".gif") == 0 ||
           strcasecmp(ext, ".bmp") == 0;
}

static int nat_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            // 按数字串长度与字典序比较，避免 32 位平台 strtoul 截断溢出破坏自然序。
            // Compare digit runs by significant length then lexicographically to avoid 32-bit strtoul overflow.
            const char *a0 = a, *b0 = b;
            while (*a == '0') a++;
            while (*b == '0') b++;
            const char *ae = a, *be = b;
            while (isdigit((unsigned char)*ae)) ae++;
            while (isdigit((unsigned char)*be)) be++;
            size_t la = (size_t)(ae - a);
            size_t lb = (size_t)(be - b);
            if (la != lb) return (la < lb) ? -1 : 1;
            if (la > 0) {
                int cmp = memcmp(a, b, la);
                if (cmp != 0) return cmp;
            }
            // 等值时保留前导零较少者在前以保证严格弱序。
            // Tie-break equal numeric values by total digit run length for strict weak ordering.
            size_t ra = (size_t)(ae - a0);
            size_t rb = (size_t)(be - b0);
            if (ra != rb) return (ra < rb) ? -1 : 1;
            a = ae;
            b = be;
        } else {
            int ca = tolower((unsigned char)*a++);
            int cb = tolower((unsigned char)*b++);
            if (ca != cb) return ca - cb;
        }
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static epub_zip_entry_t *s_cbz_sort_ents  = NULL;
static const char       *s_cbz_sort_names = NULL;
static int cmp_cbz_zip_idx(const void *pa, const void *pb) {
    uint16_t ia = *(const uint16_t *)pa;
    uint16_t ib = *(const uint16_t *)pb;
    return nat_strcasecmp(zip_entry_name(s_cbz_sort_names, &s_cbz_sort_ents[ia]),
                          zip_entry_name(s_cbz_sort_names, &s_cbz_sort_ents[ib]));
}

static bool cbz_mount_structure(pp_book_doc_t *doc) {
    if (!epub_zip_parse_cd(doc->fp, doc->file_size, &doc->zip_entries, &doc->zip_names, &doc->zip_count)) {
        return false;
    }
    doc->spine_count = 0;
    for (uint16_t i = 0; i < doc->zip_count && doc->spine_count < EPUB_MAX_SPINE; ++i) {
        if (is_comic_image_name(zip_entry_name(doc->zip_names, &doc->zip_entries[i]))) {
            doc->spine_zip_idx[doc->spine_count++] = i;
        }
    }
    if (doc->spine_count == 0) return false;

    s_cbz_sort_ents  = doc->zip_entries;
    s_cbz_sort_names = doc->zip_names;
    qsort(doc->spine_zip_idx, doc->spine_count, sizeof(uint16_t), cmp_cbz_zip_idx);
    doc->cover_zip_idx = (int32_t)doc->spine_zip_idx[0];

    doc_reset_chapters(doc);
    for (uint16_t s = 0; s < doc->spine_count && doc->chapter_count < PP_BOOK_MAX_CHAPTERS; s += 20) {
        pp_chapter_entry_t *ce = doc_push_chapter(doc);
        if (!ce) break;
        uint16_t end_p = (s + 20 < doc->spine_count) ? (s + 20) : doc->spine_count;
        snprintf(ce->title, sizeof(ce->title), "第 %u - %u 页", (unsigned)(s + 1), (unsigned)end_p);
        ce->offset_or_spine = s;
        ce->pct_mark = (uint8_t)(((uint32_t)s * 100U) / doc->spine_count);
    }
    return true;
}

static bool cbz_load_spine(pp_book_doc_t *doc, uint16_t spine_idx) {
    uint16_t zidx = doc->spine_zip_idx[spine_idx];
    uint16_t iw = 600, ih = 900;
    (void)epub_probe_zip_image_dims(doc, zidx, &iw, &ih);
    doc->block_count    = 0;
    doc->footnote_count = 0;
    pp_rich_block_t *ib = doc_push_block(doc);
    if (!ib) return false;
    ib->kind           = PP_BLK_IMAGE;
    ib->img_src_w      = iw;
    ib->img_src_h      = ih;
    ib->img_entry_idx  = zidx;
    ib->img_full_bleed = true;
    snprintf(ib->figcaption, sizeof(ib->figcaption), "%u / %u",
             (unsigned)(spine_idx + 1), (unsigned)doc->spine_count);
    return true;
}

/* ---- 3. FictionBook 2.0 (.fb2 / .fb2.zip) 流式引擎 ---- */

// 加载完整 FB2 XML：优先复用静态 epub_inflate_pool，大于池容量时弹性借用临时 PSRAM（上限 3MB）。
// Load full FB2 XML into static inflate pool when it fits, else bounded temporary PSRAM (up to 3MB).
static uint8_t *fb2_load_full_xml_buf(pp_book_doc_t *doc, size_t *out_len, bool *out_heap) {
    *out_heap = false;
    uint8_t *pool = s_arenas->epub_inflate_pool;
    size_t   pcap = s_arenas->epub_inflate_cap;
    if (doc->fb2_is_zipped) {
        return epub_extract_text_buf(doc->fp, &doc->zip_entries[doc->fb2_zip_entry],
                                     pool, pcap, out_len, out_heap);
    }
    const size_t max_fb2 = 3U * 1024U * 1024U;
    size_t rd = (doc->file_size < max_fb2) ? (size_t)doc->file_size : max_fb2;
    uint8_t *dst = pool;
    if (rd + 1U > pcap) {
        dst = (uint8_t *)hal_psram_alloc(rd + 1U);
        if (!dst) {
            dst = pool;
            rd  = pcap - 1U;
        } else {
            *out_heap = true;
        }
    }
    if (fseek(doc->fp, 0, SEEK_SET) != 0 || fread(dst, 1, rd, doc->fp) != rd) {
        if (*out_heap) hal_psram_free(dst);
        *out_heap = false;
        return NULL;
    }
    dst[rd] = '\0';
    *out_len = rd;
    return dst;
}

static bool fb2_mount_structure(pp_book_doc_t *doc) {
    doc->sec_spans = (slice_span_t *)hal_psram_alloc(EPUB_MAX_SPINE * sizeof(slice_span_t));
    if (!doc->sec_spans) return false;
    uint8_t sig[4] = { 0 };
    if (fseek(doc->fp, 0, SEEK_SET) == 0 && fread(sig, 1, 4, doc->fp) == 4 &&
        le32(sig) == 0x04034B50U) {
        if (!epub_zip_parse_cd(doc->fp, doc->file_size, &doc->zip_entries, &doc->zip_names, &doc->zip_count)) {
            return false;
        }
        int found = -1;
        for (uint16_t i = 0; i < doc->zip_count; ++i) {
            const char *ext = strrchr(zip_entry_name(doc->zip_names, &doc->zip_entries[i]), '.');
            if ((ext && strcasecmp(ext, ".fb2") == 0) || i == 0) {
                found = (int)i;
                if (ext && strcasecmp(ext, ".fb2") == 0) break;
            }
        }
        if (found < 0) return false;
        doc->fb2_is_zipped = true;
        doc->fb2_zip_entry = (uint16_t)found;
    }

    size_t xlen = 0;
    bool xheap = false;
    uint8_t *xml_buf = fb2_load_full_xml_buf(doc, &xlen, &xheap);
    if (!xml_buf) return false;
    const char *xml = (const char *)xml_buf;

    char fn[32] = { 0 }, ln[32] = { 0 };
    extract_xml_tag_text(xml, "<first-name", "</first-name>", fn, sizeof(fn));
    extract_xml_tag_text(xml, "<last-name", "</last-name>", ln, sizeof(ln));
    if (fn[0] || ln[0]) {
        snprintf(doc->author, sizeof(doc->author), "%s%s%s", fn, (fn[0] && ln[0]) ? " " : "", ln);
    }

    // 扫描 <binary id="..."> 内嵌图片切片
    doc->fb2_bin_count = 0;
    doc->fb2_cover_bin_idx = -1;
    const char *bp = xml;
    while ((bp = strstr(bp, "<binary")) != NULL && doc->fb2_bin_count < FB2_MAX_BINARIES) {
        const char *gt = strchr(bp, '>');
        const char *eb = strstr(bp, "</binary>");
        if (!gt || !eb || eb <= gt) break;
        char tag[192];
        size_t tl = (size_t)(gt - bp + 1);
        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
        memcpy(tag, bp, tl);
        tag[tl] = '\0';
        char id[48];
        if (xml_extract_attr(tag, "id", id, sizeof(id))) {
            fb2_binary_t *bin = &doc->fb2_bins[doc->fb2_bin_count++];
            strncpy(bin->id, id, sizeof(bin->id) - 1);
            bin->b64_off = (uint32_t)((gt + 1) - xml);
            bin->b64_len = (uint32_t)(eb - (gt + 1));
        }
        bp = eb + 9;
    }

    // 探测 <coverpage><image l:href="#id"/></coverpage> 封面图
    const char *covp = strstr(xml, "<coverpage");
    const char *cove = covp ? strstr(covp, "</coverpage>") : NULL;
    if (covp && cove && doc->fb2_bin_count > 0) {
        const char *img_t = strstr(covp, "<image");
        if (img_t && img_t < cove) {
            const char *gt = strchr(img_t, '>');
            if (gt && gt < cove) {
                char tag[192], href[64] = { 0 };
                size_t tl = (size_t)(gt - img_t + 1);
                if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
                memcpy(tag, img_t, tl);
                tag[tl] = '\0';
                if (xml_extract_attr(tag, "href", href, sizeof(href)) ||
                    xml_extract_attr(tag, "l:href", href, sizeof(href))) {
                    const char *cid = (href[0] == '#') ? (href + 1) : href;
                    for (uint8_t bi = 0; bi < doc->fb2_bin_count; ++bi) {
                        if (strcmp(doc->fb2_bins[bi].id, cid) == 0) {
                            doc->fb2_cover_bin_idx = (int8_t)bi;
                            break;
                        }
                    }
                }
            }
        }
    }

    // 预提取 <body name="notes"> 中的注释定义
    doc->footnote_count = 0;
    const char *notes_body = strstr(xml, "<body name=\"notes\"");
    if (!notes_body) notes_body = strstr(xml, "<body name='notes'");
    if (notes_body) {
        const char *notes_end = strstr(notes_body, "</body>");
        const char *ns = notes_body;
        while (notes_end && (ns = strstr(ns, "<section")) != NULL && ns < notes_end) {
            const char *gt = strchr(ns, '>');
            const char *es = strstr(ns, "</section>");
            if (!gt || !es || es > notes_end) break;
            char tag[128], id[32];
            size_t tl = (size_t)(gt - ns + 1);
            if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
            memcpy(tag, ns, tl);
            tag[tl] = '\0';
            if (xml_extract_attr(tag, "id", id, sizeof(id))) {
                int fid = find_or_register_footnote_id(doc, id);
                if (fid >= 0) {
                    const char *body_s = gt + 1;
                    const char *end_t  = strstr(body_s, "</title>");
                    if (end_t && end_t < es) body_s = end_t + 8;
                    char *dst  = doc->footnotes[fid].text;
                    size_t pos = 0;
                    const char *s = body_s;
                    while (s < es && pos + 4 < sizeof(doc->footnotes[fid].text)) {
                        if (*s == '<') {
                            while (s < es && *s != '>') s++;
                            if (s < es) s++;
                            continue;
                        }
                        if (*s == '&') {
                            s++;
                            uint32_t cp = decode_html_entity(&s, es);
                            char u8[4];
                            size_t n = pp_utf8_encode(cp, u8);
                            memcpy(dst + pos, u8, n);
                            pos += n;
                        } else if (*s == '\r' || *s == '\n' || *s == '\t') {
                            if (pos > 0 && dst[pos - 1] != ' ') dst[pos++] = ' ';
                            s++;
                        } else {
                            dst[pos++] = *s++;
                        }
                    }
                    while (pos > 0 && dst[pos - 1] == ' ') pos--;
                    dst[pos] = '\0';
                    size_t lead = 0;
                    while (dst[lead] == ' ') lead++;
                    if (lead > 0) memmove(dst, dst + lead, pos - lead + 1);
                }
            }
            ns = es + 10;
        }
    }

    // 切分主 <body> 下的顶级 <section> 作为按章流式 Spine（跳过 <body name="notes">）
    // Locate primary <body> (skipping <body name="notes">) and slice top-level <section> entries.
    const char *main_body = NULL;
    const char *bscan = xml;
    while ((bscan = strstr(bscan, "<body")) != NULL) {
        char next_c = bscan[5];
        if (next_c != '>' && !isspace((unsigned char)next_c)) { bscan += 5; continue; }
        const char *gt = strchr(bscan, '>');
        if (!gt) break;
        char btag[128];
        size_t bl = (size_t)(gt - bscan + 1);
        if (bl >= sizeof(btag)) bl = sizeof(btag) - 1;
        memcpy(btag, bscan, bl);
        btag[bl] = '\0';
        char bname[32] = { 0 };
        if (xml_extract_attr(btag, "name", bname, sizeof(bname)) && strcasecmp(bname, "notes") == 0) {
            bscan = gt + 1;
            continue;
        }
        main_body = bscan;
        break;
    }
    const char *main_end  = main_body ? strstr(main_body, "</body>") : NULL;
    if (!main_body || !main_end) {
        doc->sec_spans[0] = (slice_span_t){ 0, (uint32_t)xlen };
        doc->spine_count  = 1;
        doc_reset_chapters(doc);
        pp_chapter_entry_t *ce0 = doc_push_chapter(doc);
        if (ce0) {
            strncpy(ce0->title, doc->title, sizeof(ce0->title) - 1);
            ce0->offset_or_spine = 0;
        }
        if (xheap) hal_psram_free(xml_buf);
        return true;
    }

    doc->spine_count = 0;
    doc_reset_chapters(doc);
    const char *sp = strchr(main_body, '>');
    sp = sp ? (sp + 1) : main_body;
    while (sp < main_end && doc->spine_count < EPUB_MAX_SPINE) {
        const char *s_open = strstr(sp, "<section");
        if (!s_open || s_open >= main_end) break;
        int depth = 0;
        const char *cur = s_open;
        const char *s_close = NULL;
        while (cur < main_end) {
            if (strncmp(cur, "<section", 8) == 0 && (cur[8] == '>' || isspace((unsigned char)cur[8]))) {
                depth++;
                cur += 8;
            } else if (strncmp(cur, "</section>", 10) == 0) {
                depth--;
                if (depth <= 0) { s_close = cur + 10; break; }
                cur += 10;
            } else {
                cur++;
            }
        }
        if (!s_close) s_close = main_end;

        uint16_t sidx = doc->spine_count++;
        doc->sec_spans[sidx].off = (uint32_t)(s_open - xml);
        doc->sec_spans[sidx].len = (uint32_t)(s_close - s_open);

        if (doc->chapter_count < PP_BOOK_MAX_CHAPTERS) {
            char sec_head[512];
            size_t hl = doc->sec_spans[sidx].len < sizeof(sec_head) - 1
                        ? doc->sec_spans[sidx].len : sizeof(sec_head) - 1;
            memcpy(sec_head, s_open, hl);
            sec_head[hl] = '\0';
            char stitle[PP_MAX_NAME] = { 0 };
            extract_xml_tag_text(sec_head, "<title", "</title>", stitle, sizeof(stitle));
            pp_chapter_entry_t *ce = doc_push_chapter(doc);
            if (ce) {
                if (stitle[0]) snprintf(ce->title, sizeof(ce->title), "%s", stitle);
                else snprintf(ce->title, sizeof(ce->title), "第 %u 节", (unsigned)(sidx + 1));
                ce->offset_or_spine = sidx;
            }
        }
        sp = s_close;
    }

    if (doc->spine_count == 0) {
        doc->sec_spans[0] = (slice_span_t){ (uint32_t)(main_body - xml), (uint32_t)(main_end - main_body) };
        doc->spine_count  = 1;
        doc_reset_chapters(doc);
        pp_chapter_entry_t *ce0 = doc_push_chapter(doc);
        if (ce0) {
            strncpy(ce0->title, doc->title, sizeof(ce0->title) - 1);
            ce0->offset_or_spine = 0;
        }
    }
    for (int i = 0; i < doc->chapter_count; ++i) {
        doc->chapters[i].pct_mark = (uint8_t)(((uint32_t)doc->chapters[i].offset_or_spine * 100U) /
                                              doc->spine_count);
    }
    if (xheap) hal_psram_free(xml_buf);
    return true;
}

static bool fb2_load_spine(pp_book_doc_t *doc, uint16_t spine_idx) {
    slice_span_t sp = doc->sec_spans[spine_idx];
    if (!doc->fb2_is_zipped) {
        // 非压缩 .fb2 直接按切片偏移 fseek+fread，避免每切一章重复读入整本 XML。
        // Uncompressed .fb2 reads only the target section slice directly instead of reloading the whole file.
        if (sp.off >= doc->file_size) return false;
        size_t avail = (size_t)(doc->file_size - sp.off);
        size_t len = sp.len < avail ? sp.len : avail;
        uint8_t *pool = s_arenas->epub_inflate_pool;
        size_t   pcap = s_arenas->epub_inflate_cap;
        bool heap = false;
        uint8_t *buf = pool;
        if (len + 1U > pcap) {
            if (len > 3U * 1024U * 1024U) len = 3U * 1024U * 1024U;
            buf = (uint8_t *)hal_psram_alloc(len + 1U);
            if (!buf) return false;
            heap = true;
        }
        bool rd_ok = (fseek(doc->fp, (long)sp.off, SEEK_SET) == 0 && fread(buf, 1, len, doc->fp) == len);
        if (!rd_ok) {
            if (heap) hal_psram_free(buf);
            return false;
        }
        buf[len] = '\0';
        bool ok = parse_markup_into_blocks(doc, (const char *)buf, NULL, false);
        if (heap) hal_psram_free(buf);
        return ok;
    }
    size_t xlen = 0;
    bool xheap = false;
    uint8_t *xml_buf = fb2_load_full_xml_buf(doc, &xlen, &xheap);
    if (!xml_buf) return false;
    if (sp.off >= xlen) {
        if (xheap) hal_psram_free(xml_buf);
        return false;
    }
    size_t len = (sp.off + sp.len <= xlen) ? sp.len : (xlen - sp.off);
    memmove(xml_buf, xml_buf + sp.off, len);
    xml_buf[len] = '\0';
    bool ok = parse_markup_into_blocks(doc, (const char *)xml_buf, NULL, false);
    if (xheap) hal_psram_free(xml_buf);
    return ok;
}

/* ---- 4. PalmDOC / Mobipocket (.mobi / .azw / .prc 无 DRM) 流式引擎 ---- */

static size_t palmdoc_lz77_decompress(const uint8_t *in, size_t in_len,
                                      uint8_t *out, size_t out_cap) {
    size_t ip = 0, op = 0;
    while (ip < in_len && op < out_cap) {
        uint8_t c = in[ip++];
        if (c == 0x00U || (c >= 0x09U && c <= 0x7FU)) {
            out[op++] = c;
        } else if (c >= 0x01U && c <= 0x08U) {
            for (uint8_t k = 0; k < c && ip < in_len && op < out_cap; ++k) {
                out[op++] = in[ip++];
            }
        } else if (c >= 0xC0U) {
            out[op++] = ' ';
            if (op < out_cap) out[op++] = (uint8_t)(c ^ 0x80U);
        } else {
            if (ip >= in_len) break;
            uint16_t pair = (uint16_t)((c << 8) | in[ip++]);
            size_t dist = (size_t)((pair >> 3) & 0x07FFU);
            size_t len  = (size_t)((pair & 0x07U) + 3U);
            if (dist == 0 || dist > op) continue;
            for (size_t k = 0; k < len && op < out_cap; ++k) {
                out[op] = out[op - dist];
                op++;
            }
        }
    }
    return op;
}

static size_t mobi_trim_trailing_extra(const uint8_t *rec, size_t len, uint16_t extra_flags) {
    if (extra_flags == 0 || len == 0) return len;
    // Bit 1..15 trailing entries (variable-width backward length)
    for (int bit = 15; bit >= 1; --bit) {
        if ((extra_flags & (1U << bit)) == 0 || len == 0) continue;
        size_t sz = 0, shift = 0, pos = len;
        while (pos > 0 && shift < 28) {
            uint8_t b = rec[--pos];
            sz |= (size_t)(b & 0x7FU) << shift;
            shift += 7;
            if (b & 0x80U) break;
        }
        if (sz > 0 && sz <= len) len -= sz;
    }
    if ((extra_flags & 1U) && len > 0) {
        size_t mb = (rec[len - 1] & 0x03U) + 1U;
        if (mb <= len) len -= mb;
    }
    return len;
}

static bool mobi_parse_header_internal(FILE *fp, uint32_t file_size,
                                       char *out_title, size_t title_cap,
                                       char *out_author, size_t author_cap,
                                       pp_book_doc_t *doc_opt) {
    if (file_size < 100) return false;
    uint8_t pdb[78];
    if (fseek(fp, 0, SEEK_SET) != 0 || fread(pdb, 1, 78, fp) != 78) return false;
    uint16_t nrecs = be16(pdb + 76);
    if (nrecs < 2 || nrecs > 16384 || 78U + (uint32_t)nrecs * 8U > file_size) return false;

    uint32_t *offs = (uint32_t *)hal_psram_alloc(((size_t)nrecs + 1U) * sizeof(uint32_t));
    if (!offs) return false;
    for (uint16_t i = 0; i < nrecs; ++i) {
        uint8_t ent[8];
        if (fread(ent, 1, 8, fp) != 8) { hal_psram_free(offs); return false; }
        offs[i] = be32(ent);
        if (offs[i] > file_size || (i > 0 && offs[i] < offs[i - 1])) {
            hal_psram_free(offs);
            return false;
        }
    }
    offs[nrecs] = file_size;
    if (offs[0] >= offs[1] || offs[1] > file_size) { hal_psram_free(offs); return false; }

    size_t r0_len = offs[1] - offs[0];
    if (r0_len < 16U) { hal_psram_free(offs); return false; }
    if (r0_len > 16384U) r0_len = 16384U;
    uint8_t *r0 = (uint8_t *)hal_psram_alloc(r0_len);
    if (!r0 || fseek(fp, (long)offs[0], SEEK_SET) != 0 || fread(r0, 1, r0_len, fp) != r0_len) {
        if (r0) hal_psram_free(r0);
        hal_psram_free(offs);
        return false;
    }

    uint16_t comp     = be16(r0 + 0);
    uint16_t text_cnt = be16(r0 + 8);
    uint16_t enc_type = be16(r0 + 12);
    if ((comp != 1 && comp != 2) || enc_type != 0 || text_cnt == 0 || text_cnt >= nrecs) {
        hal_psram_free(r0);
        hal_psram_free(offs);
        return false;
    }

    pp_encoding_t mobi_enc = PP_ENC_UTF8;
    bool mobi_enc_known = false;
    uint16_t extra_flags = 0;
    if (r0_len >= 132 && memcmp(r0 + 16, "MOBI", 4) == 0) {
        uint32_t mobi_hdr_len = be32(r0 + 20);
        uint32_t codepage     = be32(r0 + 28);
        if (codepage == 65001U) {
            mobi_enc = PP_ENC_UTF8;
            mobi_enc_known = true;
        } else if (codepage == 936U || codepage == 950U || codepage == 54936U) {
            mobi_enc = PP_ENC_GB18030;
            mobi_enc_known = true;
        }
        uint32_t fn_off = be32(r0 + 84);
        uint32_t fn_len = be32(r0 + 88);
        if (out_title && title_cap && fn_off < r0_len && fn_len > 0 && fn_len <= r0_len - fn_off) {
            transcode_bytes_to_utf8(mobi_enc, r0 + fn_off, fn_len, out_title, title_cap);
        }
        uint32_t exth_flags = be32(r0 + 128);
        // extra_flags 位于 record 0 偏移 0xF2..0xF3（MOBI 头内偏移 0xE2..0xE3），兼容 232B 标准 MOBI 6。
        // extra_flags lives at record 0 offset 0xF2..0xF3 (MOBI hdr offset 0xE2..0xE3), supporting 232B MOBI 6.
        if (mobi_hdr_len >= 0xE4U && r0_len >= 0xF4U) {
            extra_flags = be16(r0 + 0xF2U);
        }
        if ((exth_flags & 0x40U) && mobi_hdr_len <= r0_len &&
            r0_len - mobi_hdr_len >= 28U && memcmp(r0 + 16U + mobi_hdr_len, "EXTH", 4) == 0) {
            uint32_t exth_pos = 16U + mobi_hdr_len;
            uint32_t exth_cnt = be32(r0 + exth_pos + 8);
            size_t ep = exth_pos + 12U;
            for (uint32_t k = 0; k < exth_cnt && ep + 8 <= r0_len; ++k) {
                uint32_t rtype = be32(r0 + ep);
                uint32_t rlen  = be32(r0 + ep + 4);
                if (rlen < 8 || rlen > r0_len - ep) break;
                if (rtype == 100U && out_author && author_cap) {
                    transcode_bytes_to_utf8(mobi_enc, r0 + ep + 8, rlen - 8, out_author, author_cap);
                }
                ep += rlen;
            }
        }
    }
    hal_psram_free(r0);

    if (!doc_opt) {
        hal_psram_free(offs);
        return true;
    }

    doc_opt->mobi_compression = comp;
    doc_opt->mobi_text_recs   = text_cnt;
    doc_opt->mobi_extra_flags = extra_flags;
    doc_opt->mobi_enc         = mobi_enc;
    doc_opt->mobi_enc_known   = mobi_enc_known;
    doc_opt->mobi_rec_offs    = offs;
    doc_opt->mobi_total_recs  = nrecs;
    doc_opt->spine_count      = (uint16_t)((text_cnt + MOBI_RECS_PER_SPINE - 1) / MOBI_RECS_PER_SPINE);
    if (doc_opt->spine_count > EPUB_MAX_SPINE) doc_opt->spine_count = EPUB_MAX_SPINE;

    doc_reset_chapters(doc_opt);
    for (uint16_t s = 0; s < doc_opt->spine_count && doc_opt->chapter_count < PP_BOOK_MAX_CHAPTERS; ++s) {
        pp_chapter_entry_t *ce = doc_push_chapter(doc_opt);
        if (!ce) break;
        snprintf(ce->title, sizeof(ce->title), "第 %u 节", (unsigned)(s + 1));
        ce->offset_or_spine = s;
        ce->pct_mark = (uint8_t)(((uint32_t)s * 100U) / doc_opt->spine_count);
    }
    return true;
}

static bool mobi_load_spine(pp_book_doc_t *doc, uint16_t spine_idx) {
    uint16_t r_start = (uint16_t)(1U + spine_idx * MOBI_RECS_PER_SPINE);
    uint16_t r_end   = (uint16_t)(r_start + MOBI_RECS_PER_SPINE);
    if (r_end > (uint16_t)(doc->mobi_text_recs + 1U)) r_end = (uint16_t)(doc->mobi_text_recs + 1U);
    if (r_start >= r_end) return false;

    // 在 epub_inflate_pool 前半区放解压原文，后半区放 UTF-8 转码结果
    uint8_t *raw_out  = s_arenas->epub_inflate_pool;
    size_t   half_cap = s_arenas->epub_inflate_cap / 2 - 4;
    char    *utf8_out = (char *)(s_arenas->epub_inflate_pool + s_arenas->epub_inflate_cap / 2);
    size_t   raw_used = 0;

    const size_t comp_rec_cap = 8192U;
    uint8_t *comp_rec = (uint8_t *)hal_psram_alloc(comp_rec_cap);
    if (!comp_rec) return false;
    for (uint16_t r = r_start; r < r_end && raw_used + 4200U < half_cap; ++r) {
        if (doc->mobi_rec_offs[r + 1] <= doc->mobi_rec_offs[r]) continue;
        size_t clen = doc->mobi_rec_offs[r + 1] - doc->mobi_rec_offs[r];
        if (clen > comp_rec_cap) clen = comp_rec_cap;
        if (fseek(doc->fp, (long)doc->mobi_rec_offs[r], SEEK_SET) != 0 ||
            fread(comp_rec, 1, clen, doc->fp) != clen) break;
        clen = mobi_trim_trailing_extra(comp_rec, clen, doc->mobi_extra_flags);
        if (doc->mobi_compression == 1) {
            size_t avail = (raw_used < half_cap) ? (half_cap - raw_used) : 0U;
            size_t cp_len = clen < avail ? clen : avail;
            if (cp_len > 0) {
                memcpy(raw_out + raw_used, comp_rec, cp_len);
                raw_used += cp_len;
            }
        } else {
            raw_used += palmdoc_lz77_decompress(comp_rec, clen, raw_out + raw_used, half_cap - raw_used);
        }
    }
    hal_psram_free(comp_rec);
    raw_out[raw_used] = '\0';

    size_t skip = 0;
    pp_encoding_t enc = doc->mobi_enc;
    // 仅在 MOBI 头未显式声明编码时自动探测，防止 4KB 边界截断 UTF-8 被误判为 GBK。
    // Only auto-detect when MOBI header omitted an explicit codepage, avoiding UTF-8->GBK misdetection.
    if (!doc->mobi_enc_known) {
        enc = pp_encoding_detect(raw_out, raw_used, &skip);
    }
    if (enc == PP_ENC_UTF8 || enc == PP_ENC_UTF8_BOM) {
        if (raw_used - skip >= 3U && raw_out[skip] == 0xEFU &&
            raw_out[skip + 1] == 0xBBU && raw_out[skip + 2] == 0xBFU) {
            skip += 3U;
        }
        // 安全跳过 4KB 分片头部可能残留的 1~3 个孤立 UTF-8 续字节 (0x80..0xBF)。
        // Skip up to 3 stray leading UTF-8 continuation bytes at 4KB record boundaries.
        size_t cont = 0;
        while (skip + cont < raw_used && cont < 3U &&
               (raw_out[skip + cont] & 0xC0U) == 0x80U) {
            cont++;
        }
        skip += cont;
    }
    transcode_bytes_to_utf8(enc, raw_out + skip, raw_used - skip, utf8_out, half_cap);

    bool has_html_tags = (strstr(utf8_out, "<p") != NULL || strstr(utf8_out, "<P") != NULL ||
                          strstr(utf8_out, "<div") != NULL || strstr(utf8_out, "<br") != NULL ||
                          strstr(utf8_out, "<h1") != NULL || strstr(utf8_out, "<h2") != NULL);
    doc->footnote_count = 0;
    return parse_markup_into_blocks(doc, utf8_out, NULL, !has_html_tags);
}

/* ---- 5. HTML (.html / .htm / .xhtml) 流式分片引擎 ---- */

static bool ensure_doc_fp(pp_book_doc_t *doc);

// 按文档编码将任意字节偏移对齐至合法字符/码元边界，防止 UTF-8/UTF-16/GB18030 半字乱码。
// Align an arbitrary byte offset onto a valid character/code-unit boundary for the document's encoding.
static uint32_t align_offset_to_encoding(pp_book_doc_t *doc, uint32_t target) {
    if (!doc || doc->file_size <= doc->txt_bom_len) return doc ? doc->txt_bom_len : 0U;
    if (target < doc->txt_bom_len) target = doc->txt_bom_len;
    if (target >= doc->file_size) return doc->file_size;
    if (!ensure_doc_fp(doc)) return target;

    if (doc->txt_enc == PP_ENC_UTF8 || doc->txt_enc == PP_ENC_UTF8_BOM) {
        if (target > doc->txt_bom_len && fseek(doc->fp, (long)target, SEEK_SET) == 0) {
            uint8_t probe[4] = { 0 };
            size_t got = fread(probe, 1, sizeof(probe), doc->fp);
            size_t skip = 0;
            while (skip < got && skip < 3U && (probe[skip] & 0xC0U) == 0x80U) skip++;
            if (skip > 0U) {
                if (target + (uint32_t)skip < doc->file_size) {
                    target += (uint32_t)skip;
                } else {
                    // 落在文件末尾最后一个多字节 UTF-8 字符的续字节上时回退至其首字节。
                    // Step backward to the lead byte when target falls inside the final UTF-8 char at EOF.
                    uint32_t back = (target - doc->txt_bom_len > 3U) ? (target - 3U) : doc->txt_bom_len;
                    uint8_t bbuf[4] = { 0 };
                    size_t blen = (size_t)(target - back);
                    if (blen > 0 && fseek(doc->fp, (long)back, SEEK_SET) == 0 &&
                        fread(bbuf, 1, blen, doc->fp) == blen) {
                        for (size_t k = blen; k > 0; --k) {
                            if ((bbuf[k - 1] & 0xC0U) != 0x80U) {
                                target = back + (uint32_t)(k - 1);
                                break;
                            }
                        }
                    }
                }
            }
        }
        return target;
    }

    if (doc->txt_enc == PP_ENC_UTF16_LE || doc->txt_enc == PP_ENC_UTF16_BE) {
        // 强制对齐到 BOM 后的 2 字节边界，并避开 UTF-16 低代理项 (0xDC00..0xDFFF)。
        // Enforce 2-byte alignment after BOM and avoid landing on a UTF-16 low surrogate.
        if (((target - doc->txt_bom_len) & 1U) != 0) {
            target--;
        }
        if (target + 2U <= doc->file_size && fseek(doc->fp, (long)target, SEEK_SET) == 0) {
            uint8_t u16[2] = { 0 };
            if (fread(u16, 1, 2, doc->fp) == 2) {
                uint16_t w = (doc->txt_enc == PP_ENC_UTF16_LE) ? le16(u16) : be16(u16);
                if (w >= 0xDC00U && w <= 0xDFFFU) {
                    if (target + 2U < doc->file_size) target += 2U;
                    else if (target >= doc->txt_bom_len + 2U) target -= 2U;
                }
            }
        }
        return target;
    }

    if (doc->txt_enc == PP_ENC_GB18030 && target > doc->txt_bom_len) {
        // 迭代向前搜索直到找到安全单字节锚点（<0x30 绝不是 GB18030 续字节）或抵达 txt_bom_len，
        // 杜绝超 256B 长中文段落在未对齐字节起解导致 50% 概率整段乱码。
        // Iteratively scan backward for a guaranteed <0x30 sync byte (or txt_bom_len) before forward-decoding
        // so long >256B CJK paragraphs never misalign onto a GBK trail byte.
        uint32_t sync_off = doc->txt_bom_len;
        uint32_t scan_end = target;
        uint8_t sbuf[512];
        bool found_sync = false;
        while (scan_end > doc->txt_bom_len && !found_sync) {
            uint32_t scan_start = (scan_end - doc->txt_bom_len > sizeof(sbuf))
                ? (scan_end - (uint32_t)sizeof(sbuf))
                : doc->txt_bom_len;
            size_t len = (size_t)(scan_end - scan_start);
            if (fseek(doc->fp, (long)scan_start, SEEK_SET) != 0 || fread(sbuf, 1, len, doc->fp) != len) {
                break;
            }
            for (size_t i = len; i > 0; --i) {
                if (sbuf[i - 1] < 0x30U) {
                    sync_off = scan_start + (uint32_t)i;
                    found_sync = true;
                    break;
                }
            }
            scan_end = scan_start;
        }
        uint32_t cur = sync_off;
        while (cur < target && cur < doc->file_size) {
            size_t to_rd = (size_t)(doc->file_size - cur);
            if (to_rd > sizeof(sbuf)) to_rd = sizeof(sbuf);
            if (fseek(doc->fp, (long)cur, SEEK_SET) != 0) break;
            size_t got = fread(sbuf, 1, to_rd, doc->fp);
            if (got == 0) break;
            size_t safe_end = (cur + (uint32_t)got < doc->file_size && got > 4U) ? (got - 4U) : got;
            size_t pos = 0;
            while (pos < safe_end && cur + (uint32_t)pos < target) {
                size_t before = pos;
                (void)pp_encoding_next_cp(PP_ENC_GB18030, sbuf, got, &pos);
                if (pos <= before) pos = before + 1U;
            }
            if (pos == 0) break;
            cur += (uint32_t)pos;
        }
        if (cur < doc->file_size) target = cur;
        return target;
    }
    return target;
}

static bool html_mount_structure(pp_book_doc_t *doc) {
    const size_t head_cap = 4096U;
    uint8_t *sample = (uint8_t *)hal_psram_alloc(head_cap);
    char *utf8_head = (char *)hal_psram_alloc(head_cap);
    if (!sample || !utf8_head) {
        hal_psram_free(sample);
        hal_psram_free(utf8_head);
        return false;
    }
    size_t slen = 0;
    if (fseek(doc->fp, 0, SEEK_SET) == 0) slen = fread(sample, 1, head_cap - 1U, doc->fp);
    sample[slen] = '\0';

    size_t bom = 0;
    doc->txt_enc = pp_encoding_detect(sample, slen, &bom);
    doc->txt_bom_len = (uint32_t)bom;

    transcode_bytes_to_utf8(doc->txt_enc, sample + bom, slen - bom, utf8_head, head_cap);
    char htitle[PP_MAX_NAME] = { 0 };
    extract_xml_tag_text(utf8_head, "<title", "</title>", htitle, sizeof(htitle));
    hal_psram_free(utf8_head);
    hal_psram_free(sample);

    // 按约 24KB 且对齐到 '>' 边界切分 HTML 大文件
    doc->sec_spans = (slice_span_t *)hal_psram_alloc(EPUB_MAX_SPINE * sizeof(slice_span_t));
    if (!doc->sec_spans) return false;
    const uint32_t slice_target = 24576U;
    uint32_t cur = doc->txt_bom_len;
    doc->spine_count = 0;
    while (cur < doc->file_size && doc->spine_count < EPUB_MAX_SPINE) {
        uint32_t end = (doc->file_size - cur > slice_target) ? (cur + slice_target) : doc->file_size;
        if (end < doc->file_size) {
            if (doc->txt_enc == PP_ENC_UTF16_LE || doc->txt_enc == PP_ENC_UTF16_BE) {
                // UTF-16 按 2 字节码元对齐并扫描 '>' (0x003E)，绝不落到奇数偏移。
                // Align UTF-16 slices to 2-byte units and scan 16-bit code units for '>'.
                if (((end - doc->txt_bom_len) & 1U) != 0) end--;
                if (end <= cur && cur + 2U <= doc->file_size) end = cur + 2U;
                if (fseek(doc->fp, (long)end, SEEK_SET) == 0) {
                    uint8_t tail[512];
                    size_t tn = fread(tail, 1, sizeof(tail), doc->fp);
                    bool found_gt = false;
                    for (size_t i = 0; i + 1 < tn; i += 2) {
                        uint16_t u = (doc->txt_enc == PP_ENC_UTF16_LE) ? le16(tail + i) : be16(tail + i);
                        if (u == 0x003EU) {
                            end += (uint32_t)(i + 2);
                            found_gt = true;
                            break;
                        }
                    }
                    if (!found_gt) {
                        end = align_offset_to_encoding(doc, end);
                    }
                }
            } else if (fseek(doc->fp, (long)end, SEEK_SET) == 0) {
                uint8_t tail[512];
                size_t tn = fread(tail, 1, sizeof(tail), doc->fp);
                bool found_gt = false;
                for (size_t i = 0; i < tn; ++i) {
                    if (tail[i] == '>') {
                        end += (uint32_t)(i + 1);
                        found_gt = true;
                        break;
                    }
                }
                if (!found_gt) {
                    end = align_offset_to_encoding(doc, end);
                }
            }
            if (end <= cur) end = (doc->file_size - cur > slice_target) ? (cur + slice_target) : doc->file_size;
            if (end > doc->file_size) end = doc->file_size;
        }
        uint16_t sidx = doc->spine_count++;
        doc->sec_spans[sidx] = (slice_span_t){ cur, end - cur };
        cur = end;
    }
    if (doc->spine_count == 0) return false;

    doc_reset_chapters(doc);
    for (uint16_t s = 0; s < doc->spine_count && doc->chapter_count < PP_BOOK_MAX_CHAPTERS; ++s) {
        pp_chapter_entry_t *ce = doc_push_chapter(doc);
        if (!ce) break;
        if (s == 0 && htitle[0]) snprintf(ce->title, sizeof(ce->title), "%s", htitle);
        else snprintf(ce->title, sizeof(ce->title), "第 %u 节", (unsigned)(s + 1));
        ce->offset_or_spine = s;
        ce->pct_mark = (uint8_t)(((uint32_t)s * 100U) / doc->spine_count);
    }
    return true;
}

static bool html_load_spine(pp_book_doc_t *doc, uint16_t spine_idx) {
    slice_span_t sp = doc->sec_spans[spine_idx];
    size_t half = s_arenas->epub_inflate_cap / 2 - 4;
    size_t to_rd = sp.len < half ? sp.len : half;
    uint8_t *raw = s_arenas->epub_inflate_pool;
    char    *u8  = (char *)(s_arenas->epub_inflate_pool + s_arenas->epub_inflate_cap / 2);
    if (fseek(doc->fp, (long)sp.off, SEEK_SET) != 0) return false;
    size_t got = fread(raw, 1, to_rd, doc->fp);
    if (got == 0) return false;
    transcode_bytes_to_utf8(doc->txt_enc, raw, got, u8, half);
    doc->footnote_count = 0;
    return parse_markup_into_blocks(doc, u8, NULL, false);
}

/* ---- 6. TXT / Markdown (.md) / RTF (.rtf) 字节流滑动窗口族 ---- */

static bool is_cjk_numeral_or_digit(uint32_t cp) {
    if ((cp >= '0' && cp <= '9') || (cp >= 0xFF10U && cp <= 0xFF19U)) return true;
    switch (cp) {
        case 0x96F6U: case 0x4E00U: case 0x4E8CU: case 0x4E09U: case 0x56DBU:
        case 0x4E94U: case 0x516DU: case 0x4E03U: case 0x516BU: case 0x4E5DU:
        case 0x5341U: case 0x767EU: case 0x5343U: case 0x4E07U: case 0x4E24U:
        case 0x3007U:
            return true;
        default:
            return false;
    }
}

static bool is_chapter_unit(uint32_t cp) {
    switch (cp) {
        case 0x7AE0U: case 0x8282U: case 0x56DEU: case 0x5377U:
        case 0x96C6U: case 0x90E8U: case 0x7BC7U:
            return true;
        default:
            return false;
    }
}

static bool match_chinese_chapter_heading(const uint32_t *cps, size_t n) {
    size_t i = 0;
    while (i < n && (cps[i] == ' ' || cps[i] == '\t' || cps[i] == 0x3000U)) i++;
    if (i >= n || (n - i) > 38) return false;

    if (cps[i] == 0x7B2CU && i + 2 < n) {
        size_t j = i + 1;
        while (j < n && is_cjk_numeral_or_digit(cps[j])) j++;
        if (j > i + 1 && j < n && is_chapter_unit(cps[j])) return true;
    }

    char utf8[64] = { 0 };
    size_t upos = 0;
    for (size_t k = i; k < n && k < i + 6 && upos + 5 < sizeof(utf8); ++k) {
        char tmp[4];
        size_t l = pp_utf8_encode(cps[k], tmp);
        memcpy(utf8 + upos, tmp, l);
        upos += l;
    }
    const char *specials[] = { "序言", "序章", "楔子", "引子", "前言", "尾声", "后记", "番外" };
    for (size_t s = 0; s < sizeof(specials) / sizeof(specials[0]); ++s) {
        size_t sl = strlen(specials[s]);
        if (strncmp(utf8, specials[s], sl) == 0) {
            const char *rest = utf8 + sl;
            if (*rest == '\0' || *rest == ' ' || *rest == '\t' || *rest == ':' || *rest == '-' ||
                strncmp(rest, "　", 3) == 0 || strncmp(rest, "：", 3) == 0 ||
                strncmp(rest, "—", 3) == 0 || strncmp(rest, "·", 2) == 0 ||
                (*rest >= '0' && *rest <= '9')) {
                return true;
            }
        }
    }
    return false;
}

static bool match_md_heading(const uint32_t *cps, size_t n, size_t *out_text_start) {
    size_t i = 0;
    while (i < n && cps[i] == '#') i++;
    if (i == 0 || i > 6 || i >= n || (cps[i] != ' ' && cps[i] != '\t')) return false;
    while (i < n && (cps[i] == ' ' || cps[i] == '\t')) i++;
    if (i >= n) return false;
    if (out_text_start) *out_text_start = i;
    return true;
}

static void stream_try_emit_chapter_line(pp_book_doc_t *doc, const uint32_t *line_cps,
                                         size_t line_len, uint32_t line_byte_off,
                                         bool *in_md_fence) {
    while (line_len > 0 && (line_cps[line_len - 1] == ' ' ||
                            line_cps[line_len - 1] == '\t' ||
                            line_cps[line_len - 1] == 0x3000U)) {
        line_len--;
    }
    if (line_len == 0) return;
    size_t trim_i = 0;
    while (trim_i < line_len && (line_cps[trim_i] == ' ' || line_cps[trim_i] == '\t')) trim_i++;
    bool fence_line = doc->fmt == PP_FMT_MD && trim_i + 2 < line_len &&
        line_cps[trim_i] == '`' && line_cps[trim_i + 1] == '`' && line_cps[trim_i + 2] == '`';
    size_t title_k = 0;
    bool is_chap = false;
    if (fence_line) {
        *in_md_fence = !(*in_md_fence);
    } else if (!(*in_md_fence) && doc->fmt == PP_FMT_MD && match_md_heading(line_cps, line_len, &title_k)) {
        is_chap = true;
    } else if (!(*in_md_fence) && line_len <= 40 && match_chinese_chapter_heading(line_cps, line_len)) {
        while (title_k < line_len && (line_cps[title_k] == ' ' || line_cps[title_k] == '\t' || line_cps[title_k] == 0x3000U)) {
            title_k++;
        }
        is_chap = true;
    }
    if (is_chap && doc->chapter_count < PP_BOOK_MAX_CHAPTERS) {
        pp_chapter_entry_t *ce = doc_push_chapter(doc);
        if (!ce) return;
        size_t up = 0;
        for (size_t k = title_k; k < line_len && up + 5 < sizeof(ce->title); ++k) {
            char tmp[4];
            size_t n = pp_utf8_encode(line_cps[k], tmp);
            memcpy(ce->title + up, tmp, n);
            up += n;
        }
        ce->title[up] = '\0';
        ce->offset_or_spine = line_byte_off;
        ce->pct_mark = doc->file_size > 0
            ? (uint8_t)(((uint64_t)line_byte_off * 100ULL) / doc->file_size) : 0;
    }
}

static void stream_scan_chapters(pp_book_doc_t *doc) {
    doc_reset_chapters(doc);
    char cache_path[PP_MAX_PATH] = { 0 };
    if (hal_storage_is_mounted() && doc->crc32 != 0) {
        pp_store_ensure_sd_dirs();
        snprintf(cache_path, sizeof(cache_path), "%s/.picopure/cache/%08x.idx",
                 hal_sdcard_root(), (unsigned)doc->crc32);
        FILE *fc = fopen(cache_path, "rb");
        if (fc) {
            uint32_t magic = 0, cnt = 0;
            if (fread(&magic, 4, 1, fc) == 1 && magic == 0x50494459U &&
                fread(&cnt, 4, 1, fc) == 1 && cnt > 0 && cnt <= PP_BOOK_MAX_CHAPTERS &&
                doc_ensure_chapter_cap(doc, (int)cnt)) {
                if (fread(doc->chapters, sizeof(pp_chapter_entry_t), cnt, fc) == cnt) {
                    bool idx_valid = true;
                    for (uint32_t ci = 0; ci < cnt; ++ci) {
                        doc->chapters[ci].title[PP_MAX_NAME - 1] = '\0';
                        if (doc->chapters[ci].offset_or_spine >= doc->file_size) {
                            idx_valid = false;
                            break;
                        }
                    }
                    if (idx_valid) {
                        doc->chapter_count = (int)cnt;
                        fclose(fc);
                        return;
                    }
                }
            }
            fclose(fc);
        }
    }

    const uint32_t scan_limit = doc->file_size > 16U * 1024U * 1024U ? 16U * 1024U * 1024U : doc->file_size;
    uint8_t *chunk = s_arenas ? s_arenas->epub_inflate_pool : NULL;
    const size_t chunk_cap = 32768U;
    if (!chunk || s_arenas->epub_inflate_cap < chunk_cap) return;

    uint32_t file_pos = doc->txt_bom_len;
    if (fseek(doc->fp, (long)file_pos, SEEK_SET) != 0) return;
    bool at_line_start = true;
    bool in_md_fence = false;
    uint32_t line_byte_off = file_pos;
    uint32_t line_cps[64];
    size_t line_len = 0;
    size_t carry = 0;
    uint32_t read_cursor = file_pos;

    while ((read_cursor < scan_limit || carry > 0) && doc->chapter_count < PP_BOOK_MAX_CHAPTERS) {
        size_t space = chunk_cap - carry;
        size_t rem   = (read_cursor < scan_limit) ? (size_t)(scan_limit - read_cursor) : 0U;
        size_t to_rd = rem > space ? space : rem;
        size_t got_new = (to_rd > 0) ? fread(chunk + carry, 1, to_rd, doc->fp) : 0U;
        read_cursor += (uint32_t)got_new;
        size_t got = carry + got_new;
        if (got == 0) break;

        uint32_t buf_base_off = read_cursor - (uint32_t)got;
        bool at_eof = (read_cursor >= scan_limit || got_new == 0);
        size_t safe_end = (!at_eof && got > 8U) ? (got - 4U) : got;
        size_t pos = 0;
        while (pos < safe_end) {
            size_t before = pos;
            uint32_t cp = pp_encoding_next_cp(doc->txt_enc, chunk, got, &pos);
            if (cp == '\r') continue;
            if (cp == '\n') {
                stream_try_emit_chapter_line(doc, line_cps, line_len, line_byte_off, &in_md_fence);
                line_len = 0;
                at_line_start = true;
                if (doc->chapter_count >= PP_BOOK_MAX_CHAPTERS) break;
                continue;
            }
            if (at_line_start) {
                line_byte_off = buf_base_off + (uint32_t)before;
                at_line_start = false;
            }
            if (line_len < 60) line_cps[line_len++] = cp;
        }
        carry = (pos < got) ? (got - pos) : 0U;
        if (carry > 0 && !at_eof) {
            memmove(chunk, chunk + pos, carry);
        } else {
            carry = 0;
        }
    }
    if (line_len > 0 && doc->chapter_count < PP_BOOK_MAX_CHAPTERS) {
        stream_try_emit_chapter_line(doc, line_cps, line_len, line_byte_off, &in_md_fence);
    }

    if (doc->chapter_count == 0) {
        pp_chapter_entry_t *ce = doc_push_chapter(doc);
        if (ce) {
            strncpy(ce->title, "全文开始", sizeof(ce->title) - 1);
            ce->offset_or_spine = doc->txt_bom_len;
            ce->pct_mark = 0;
        }
    } else if (cache_path[0] && doc->chapters) {
        FILE *fw = fopen(cache_path, "wb");
        if (fw) {
            uint32_t magic = 0x50494459U, cnt = (uint32_t)doc->chapter_count;
            (void)fwrite(&magic, 4, 1, fw);
            (void)fwrite(&cnt, 4, 1, fw);
            (void)fwrite(doc->chapters, sizeof(pp_chapter_entry_t), cnt, fw);
            fclose(fw);
        }
    }
}

// 确保书籍底层 FILE 句柄已打开（休眠唤醒或延迟恢复后按需自动重开并合法挂接 8KB 缓冲）。
// Ensure doc->fp is open (auto-reopen after sleep suspend with ISO C99 setvbuf before first I/O).
static bool ensure_doc_fp(pp_book_doc_t *doc) {
    if (!doc) return false;
    if (doc->fp) return true;
    if (!doc->path[0]) return false;
    FILE *fp = fopen(doc->path, "rb");
    if (!fp) return false;
    (void)setvbuf(fp, NULL, _IOFBF, 8192);
    doc->fp = fp;
    return true;
}

static bool txt_load_window_blocks(pp_book_doc_t *doc, uint32_t start_byte, bool unwrap_hard_breaks) {
    if (!doc || !s_arenas) return false;
    if (start_byte < doc->txt_bom_len) start_byte = doc->txt_bom_len;
    if (start_byte >= doc->file_size) return false;
    if (!ensure_doc_fp(doc)) return false;

    size_t raw_cap = 32768U;
    if (raw_cap > s_arenas->epub_inflate_cap) raw_cap = s_arenas->epub_inflate_cap;
    uint8_t *raw = s_arenas->epub_inflate_pool;
    size_t to_rd = (doc->file_size - start_byte) > raw_cap ? raw_cap : (doc->file_size - start_byte);
    if (fseek(doc->fp, (long)start_byte, SEEK_SET) != 0) return false;
    size_t got = fread(raw, 1, to_rd, doc->fp);
    if (got == 0) return false;

    size_t half_u32 = s_arenas->chapter_text_cap / (2U * sizeof(uint32_t));
    size_t max_cps  = 24000U;
    if (half_u32 > 128U && max_cps > half_u32 - 64U) max_cps = half_u32 - 64U;
    uint32_t *cp_buf  = (uint32_t *)s_arenas->chapter_text_pool;
    uint32_t *off_buf = cp_buf + half_u32;

    size_t n_cps = 0, pos = 0;
    size_t safe_got = (start_byte + got < doc->file_size && got > 8) ? (got - 4) : got;
    while (pos < safe_got && n_cps < max_cps) {
        size_t b0 = pos;
        uint32_t cp = pp_encoding_next_cp(doc->txt_enc, raw, got, &pos);
        if (cp == '\r') continue;
        cp_buf[n_cps]  = cp;
        off_buf[n_cps] = start_byte + (uint32_t)b0;
        n_cps++;
    }
    if (n_cps == 0) return false;

    // 使用真实消耗结束偏移 start_byte + pos 取代错误的 last_cp_off + 1，消除多字节尾字与 \r\n 幽灵页。
    // Use exact consumed byte offset (start_byte + pos) instead of last_cp_off + 1 to prevent multibyte ghost pages.
    const uint32_t win_end = (start_byte + got >= doc->file_size && pos >= safe_got)
        ? doc->file_size
        : (start_byte + (uint32_t)pos);

    doc->block_count = 0;
    size_t i = 0;
    while (i < n_cps && doc->block_count < EPUB_MAX_BLOCKS) {
        while (i < n_cps && cp_buf[i] == '\n') i++;
        if (i >= n_cps) break;

        size_t para_start = i;
        size_t out_write  = i;
        int cur_line_chars = 0;
        uint32_t last_non_ws = 0;

        while (i < n_cps) {
            if (cp_buf[i] == '\n') {
                uint32_t next_cp = (i + 1 < n_cps) ? cp_buf[i + 1] : 0;
                if (unwrap_hard_breaks &&
                    pp_cjk_should_unwrap_hard_break(last_non_ws, next_cp, cur_line_chars)) {
                    cur_line_chars = 0;
                    i++;
                    continue;
                }
                i++;
                break;
            }
            cp_buf[out_write]  = cp_buf[i];
            off_buf[out_write] = off_buf[i];
            if (cp_buf[i] != ' ' && cp_buf[i] != 0x3000U) {
                last_non_ws = cp_buf[i];
                cur_line_chars++;
            }
            out_write++;
            i++;
        }

        size_t plen = out_write - para_start;
        if (plen > 0) {
            pp_rich_block_t *blk = doc_push_block(doc);
            if (!blk) break;
            blk->kind = match_chinese_chapter_heading(cp_buf + para_start, plen)
                ? PP_BLK_HEADING : PP_BLK_PARAGRAPH;
            blk->src_offset      = off_buf[para_start];
            blk->src_end_offset  = (i < n_cps) ? off_buf[i] : win_end;
            blk->codepoints      = cp_buf + para_start;
            blk->cp_byte_offsets = off_buf + para_start;
            blk->cp_count        = (uint32_t)plen;
        }
    }
    while (i < n_cps && cp_buf[i] == '\n') i++;
    const uint32_t actual_win_end = (i < n_cps) ? off_buf[i] : win_end;
    for (uint16_t b = 0; b + 1U < doc->block_count; ++b) {
        doc->blocks[b].src_end_offset = doc->blocks[b + 1U].src_offset;
    }
    if (doc->block_count > 0) {
        doc->blocks[doc->block_count - 1U].src_end_offset = actual_win_end;
    }
    doc->stream_win_valid    = (doc->block_count > 0);
    doc->stream_win_start    = start_byte;
    doc->stream_win_end      = actual_win_end;
    doc->stream_win_unwrap   = unwrap_hard_breaks;
    doc->stream_win_pool_gen = ++s_chapter_pool_gen;
    invalidate_prefetch(doc);
    return doc->block_count > 0;
}

static size_t strip_md_inline(uint32_t *cps, uint32_t *offs, size_t len) {
    size_t w = 0;
    for (size_t i = 0; i < len; ) {
        // 图片 ![alt](url) -> [图: alt]（前瞻限制 256 码点，避免未闭合括号退化为 O(N^2)）
        // Image ![alt](url) with 256-codepoint lookahead cap to avoid O(N^2) on unclosed brackets.
        if (cps[i] == '!' && i + 1 < len && cps[i + 1] == '[') {
            size_t rb_lim = (i + 2 + 256U < len) ? (i + 2 + 256U) : len;
            size_t rb = i + 2;
            while (rb < rb_lim && cps[rb] != ']') rb++;
            if (rb < rb_lim && rb + 1 < len && cps[rb + 1] == '(') {
                size_t rp_lim = (rb + 2 + 256U < len) ? (rb + 2 + 256U) : len;
                size_t rp = rb + 2;
                while (rp < rp_lim && cps[rp] != ')') rp++;
                if (rp < rp_lim) {
                    cps[w] = 0x3010U; offs[w++] = offs[i]; // 【
                    for (size_t k = i + 2; k < rb; ++k) { cps[w] = cps[k]; offs[w++] = offs[k]; }
                    cps[w] = 0x3011U; offs[w++] = offs[rp]; // 】
                    i = rp + 1;
                    continue;
                }
            }
        }
        // 链接 [text](url) -> text
        if (cps[i] == '[') {
            size_t rb_lim = (i + 1 + 256U < len) ? (i + 1 + 256U) : len;
            size_t rb = i + 1;
            while (rb < rb_lim && cps[rb] != ']') rb++;
            if (rb < rb_lim && rb + 1 < len && cps[rb + 1] == '(') {
                size_t rp_lim = (rb + 2 + 256U < len) ? (rb + 2 + 256U) : len;
                size_t rp = rb + 2;
                while (rp < rp_lim && cps[rp] != ')') rp++;
                if (rp < rp_lim) {
                    for (size_t k = i + 1; k < rb; ++k) { cps[w] = cps[k]; offs[w++] = offs[k]; }
                    i = rp + 1;
                    continue;
                }
            }
        }
        // 粗体/斜体/行内代码/删除线标记清理
        if (cps[i] == '*' || cps[i] == '`' || cps[i] == '~') {
            i++;
            continue;
        }
        cps[w]  = cps[i];
        offs[w] = offs[i];
        w++;
        i++;
    }
    return w;
}

static bool md_load_window_blocks(pp_book_doc_t *doc, uint32_t start_byte) {
    if (!doc || !s_arenas || start_byte >= doc->file_size) return false;
    if (start_byte < doc->txt_bom_len) start_byte = doc->txt_bom_len;
    if (!ensure_doc_fp(doc)) return false;

    size_t raw_cap = 24576U;
    if (raw_cap > s_arenas->epub_inflate_cap) raw_cap = s_arenas->epub_inflate_cap;
    uint8_t *raw = s_arenas->epub_inflate_pool;
    size_t to_rd = (doc->file_size - start_byte) > raw_cap ? raw_cap : (doc->file_size - start_byte);
    if (fseek(doc->fp, (long)start_byte, SEEK_SET) != 0) return false;
    size_t got = fread(raw, 1, to_rd, doc->fp);
    if (got == 0) return false;

    size_t half_u32 = s_arenas->chapter_text_cap / (2U * sizeof(uint32_t));
    size_t max_cps  = 16000U;
    if (half_u32 > 128U && max_cps > half_u32 - 64U) max_cps = half_u32 - 64U;
    uint32_t *cp_buf  = (uint32_t *)s_arenas->chapter_text_pool;
    uint32_t *off_buf = cp_buf + half_u32;

    size_t n_cps = 0, pos = 0;
    size_t safe_got = (start_byte + got < doc->file_size && got > 8) ? (got - 4) : got;
    while (pos < safe_got && n_cps < max_cps) {
        size_t b0 = pos;
        uint32_t cp = pp_encoding_next_cp(doc->txt_enc, raw, got, &pos);
        if (cp == '\r') continue;
        cp_buf[n_cps]  = cp;
        off_buf[n_cps] = start_byte + (uint32_t)b0;
        n_cps++;
    }
    if (n_cps == 0) return false;
    const uint32_t win_end = (start_byte + got >= doc->file_size && pos >= safe_got)
        ? doc->file_size
        : (start_byte + (uint32_t)pos);

    doc->block_count = 0;
    size_t i = 0;
    bool in_fence = false;

    while (i < n_cps && doc->block_count < EPUB_MAX_BLOCKS) {
        while (i < n_cps && cp_buf[i] == '\n') i++;
        if (i >= n_cps) break;

        size_t ls = i;
        while (i < n_cps && cp_buf[i] != '\n') i++;
        size_t le = i;
        if (i < n_cps && cp_buf[i] == '\n') i++;
        size_t llen = le - ls;
        if (llen == 0) continue;

        if (llen >= 3 && cp_buf[ls] == '`' && cp_buf[ls + 1] == '`' && cp_buf[ls + 2] == '`') {
            in_fence = !in_fence;
            continue;
        }
        if (!in_fence && llen >= 3 && (cp_buf[ls] == '-' || cp_buf[ls] == '*')) {
            uint32_t sym = cp_buf[ls];
            size_t sym_cnt = 0;
            bool hr_only = true;
            for (size_t k = ls; k < le; ++k) {
                if (cp_buf[k] == sym) sym_cnt++;
                else if (cp_buf[k] != ' ' && cp_buf[k] != '\t') { hr_only = false; break; }
            }
            if (hr_only && sym_cnt >= 3U) {
                pp_rich_block_t *hb = doc_push_block(doc);
                if (!hb) break;
                hb->kind           = PP_BLK_HR;
                hb->src_offset     = off_buf[ls];
                hb->src_end_offset = (i < n_cps) ? off_buf[i] : win_end;
                continue;
            }
        }

        pp_block_kind_t kind = in_fence ? PP_BLK_QUOTE : PP_BLK_PARAGRAPH;
        size_t content_s = ls;
        if (!in_fence && match_md_heading(cp_buf + ls, llen, &content_s)) {
            content_s += ls;
            kind = PP_BLK_HEADING;
        } else if (!in_fence && cp_buf[ls] == '>') {
            kind = PP_BLK_QUOTE;
            content_s = ls + 1;
            if (content_s < le && cp_buf[content_s] == ' ') content_s++;
        } else if (!in_fence && (cp_buf[ls] == '-' || cp_buf[ls] == '*') &&
                   ls + 1 < le && cp_buf[ls + 1] == ' ') {
            cp_buf[ls] = 0x25CFU; // ● 列表圆点（内置字库完整收录） / Bullet glyph covered by built-in font
        }

        size_t plen = (le > content_s) ? (le - content_s) : 0;
        if (!in_fence && plen > 0) {
            plen = strip_md_inline(cp_buf + content_s, off_buf + content_s, plen);
        }
        if (plen > 0) {
            pp_rich_block_t *blk = doc_push_block(doc);
            if (!blk) break;
            blk->kind            = kind;
            blk->src_offset      = off_buf[content_s];
            blk->src_end_offset  = (i < n_cps) ? off_buf[i] : win_end;
            blk->codepoints      = cp_buf + content_s;
            blk->cp_byte_offsets = off_buf + content_s;
            blk->cp_count        = (uint32_t)plen;
        }
    }
    while (i < n_cps && cp_buf[i] == '\n') i++;
    const uint32_t actual_win_end = (i < n_cps) ? off_buf[i] : win_end;
    for (uint16_t b = 0; b + 1U < doc->block_count; ++b) {
        doc->blocks[b].src_end_offset = doc->blocks[b + 1U].src_offset;
    }
    if (doc->block_count > 0) {
        doc->blocks[doc->block_count - 1U].src_end_offset = actual_win_end;
    }
    doc->stream_win_valid    = (doc->block_count > 0);
    doc->stream_win_start    = start_byte;
    doc->stream_win_end      = actual_win_end;
    doc->stream_win_unwrap   = false;
    doc->stream_win_pool_gen = ++s_chapter_pool_gen;
    invalidate_prefetch(doc);
    return doc->block_count > 0;
}

static bool rtf_match_kw(const uint8_t *raw, size_t p, size_t got, const char *kw, size_t kw_len) {
    if (got - p < kw_len) return false;
    if (memcmp(raw + p, kw, kw_len) != 0) return false;
    if (kw_len > 2U && p + kw_len < got && isalpha((unsigned char)raw[p + kw_len])) return false;
    return true;
}

static bool rtf_load_window_blocks(pp_book_doc_t *doc, uint32_t start_byte) {
    if (!doc || !s_arenas || start_byte >= doc->file_size) return false;
    if (!ensure_doc_fp(doc)) return false;
    size_t raw_cap = 16384U;
    if (raw_cap > s_arenas->epub_inflate_cap) raw_cap = s_arenas->epub_inflate_cap;
    uint8_t *raw = s_arenas->epub_inflate_pool;

    size_t half_u32 = s_arenas->chapter_text_cap / (2U * sizeof(uint32_t));
    if (half_u32 < 256U || raw_cap < 256U) return false;
    uint32_t *cp_buf  = (uint32_t *)s_arenas->chapter_text_pool;
    uint32_t *off_buf = cp_buf + half_u32;
    size_t max_cps = 8000U;
    if (max_cps > half_u32 - 32U) max_cps = half_u32 - 32U;

    // 外层迭代循环跨 16KB 分块保留 brace_depth / skip_depth / uc_skip，并限制单次最多扫描 512KB 防止超大 \pict 卡死。
    // Outer loop preserves brace_depth/skip_depth/uc_skip across chunks with a 512 KB per-call scan cap.
    int brace_depth = 0, skip_depth = -1;
    int uc_skip = (doc->rtf_uc_skip >= 0 && doc->rtf_uc_skip <= 4) ? doc->rtf_uc_skip : 1;
    uint32_t cur_start = start_byte;
    uint32_t scan_budget = 512U * 1024U;
    uint32_t final_win_end = start_byte;
    doc->block_count = 0;

    while (cur_start < doc->file_size && (cur_start - start_byte) < scan_budget) {
        size_t to_rd = (doc->file_size - cur_start) > raw_cap ? raw_cap : (doc->file_size - cur_start);
        if (fseek(doc->fp, (long)cur_start, SEEK_SET) != 0) return false;
        size_t got = fread(raw, 1, to_rd, doc->fp);
        if (got == 0) break;
        const bool is_eof_chunk = (cur_start + (uint32_t)got >= doc->file_size);
        const size_t safe_end   = (!is_eof_chunk && got > 32U) ? (got - 32U) : got;

        size_t n_cps = 0, p = 0;
        while (p < got && n_cps + 4 < max_cps) {
            if (!is_eof_chunk && p >= safe_end && p > 0U && (raw[p] == '\\' || raw[p] == '{')) {
                break; // 留给下一块从完整控制字/分组起点解析 / Defer token spanning chunk boundary
            }
            size_t b0 = p;
            uint8_t c = raw[p++];
            if (c == '{') {
                brace_depth++;
                if (skip_depth < 0 && p < got && raw[p] == '\\') {
                    if (rtf_match_kw(raw, p, got, "\\*", 2) ||
                        rtf_match_kw(raw, p, got, "\\fonttbl", 8) ||
                        rtf_match_kw(raw, p, got, "\\colortbl", 9) ||
                        rtf_match_kw(raw, p, got, "\\stylesheet", 11) ||
                        rtf_match_kw(raw, p, got, "\\info", 5) ||
                        rtf_match_kw(raw, p, got, "\\pict", 5)) {
                        skip_depth = brace_depth;
                    }
                }
                continue;
            }
            if (c == '}') {
                if (brace_depth == skip_depth) skip_depth = -1;
                if (brace_depth > 0) brace_depth--;
                continue;
            }
            if (skip_depth >= 0) {
                // 跳过组内同样必须成对消费 \\ / \{ / \} 转义，避免破坏 brace_depth 导致后文全吞或泄出头信息！
                // Consume \\, \{, \} escape pairs inside skipped groups so brace_depth never drifts.
                if (c == '\\' && p < got) {
                    uint8_t nc = raw[p];
                    if (nc == '\\' || nc == '{' || nc == '}') p++;
                }
                continue;
            }
            if (c == '\r' || c == '\n') continue;

            if (c == '\\') {
                if (p >= got) break;
                uint8_t nc = raw[p];
                if (nc == '\\' || nc == '{' || nc == '}') {
                    cp_buf[n_cps] = nc; off_buf[n_cps++] = cur_start + (uint32_t)b0; p++;
                    continue;
                }
                if (nc == '\'') {
                    // CP936 / GB18030 单字节或双字节 \'xx\'yy 十六进制序列
                    if (p + 2 < got && isxdigit((unsigned char)raw[p + 1]) && isxdigit((unsigned char)raw[p + 2])) {
                        char h1[3] = { (char)raw[p + 1], (char)raw[p + 2], 0 };
                        uint8_t b_seq[2] = { (uint8_t)strtoul(h1, NULL, 16), 0 };
                        size_t seq_len = 1;
                        p += 3;
                        if (b_seq[0] >= 0x81U && p + 3 < got && raw[p] == '\\' && raw[p + 1] == '\'' &&
                            isxdigit((unsigned char)raw[p + 2]) && isxdigit((unsigned char)raw[p + 3])) {
                            char h2[3] = { (char)raw[p + 2], (char)raw[p + 3], 0 };
                            b_seq[1] = (uint8_t)strtoul(h2, NULL, 16);
                            seq_len = 2;
                            p += 4;
                        }
                        size_t sp = 0;
                        uint32_t cp = pp_encoding_next_cp(PP_ENC_GB18030, b_seq, seq_len, &sp);
                        cp_buf[n_cps] = cp;
                        off_buf[n_cps++] = cur_start + (uint32_t)b0;
                    } else {
                        p++;
                    }
                    continue;
                }
                // 非字母单字符控制符（如 \~ \_ \- \*）消费 1 字节，避免无进展或错位解析。
                // Consume 1-byte non-alpha RTF control symbols (\~, \_, \-, \*) cleanly.
                if (!isalpha((unsigned char)nc)) {
                    if (nc == '~') {
                        cp_buf[n_cps] = 0x00A0U; off_buf[n_cps++] = cur_start + (uint32_t)b0;
                    } else if (nc == '_') {
                        cp_buf[n_cps] = '-'; off_buf[n_cps++] = cur_start + (uint32_t)b0;
                    }
                    p++;
                    continue;
                }
                // 完整消费超长控制字字母，并对数值参数上限钳位防止有符号 int 溢出 UB。
                // Consume arbitrarily long control words and clamp numeric params against signed int overflow.
                char word[24] = { 0 };
                size_t wl = 0;
                while (p < got && isalpha((unsigned char)raw[p])) {
                    if (wl + 1 < sizeof(word)) word[wl++] = (char)raw[p];
                    p++;
                }
                int sign = 1;
                int64_t val64 = 0;
                bool has_num = false;
                if (p < got && (raw[p] == '-' || isdigit((unsigned char)raw[p]))) {
                    if (raw[p] == '-') { sign = -1; p++; }
                    while (p < got && isdigit((unsigned char)raw[p])) {
                        if (val64 < 10000000LL) {
                            val64 = val64 * 10 + (int64_t)(raw[p] - '0');
                        }
                        p++;
                        has_num = true;
                    }
                    val64 *= sign;
                }
                if (p < got && raw[p] == ' ') p++;

                if (strcmp(word, "par") == 0 || strcmp(word, "line") == 0) {
                    cp_buf[n_cps] = '\n'; off_buf[n_cps++] = cur_start + (uint32_t)b0;
                } else if (strcmp(word, "tab") == 0) {
                    cp_buf[n_cps] = ' '; off_buf[n_cps++] = cur_start + (uint32_t)b0;
                } else if (strcmp(word, "uc") == 0 && has_num && val64 >= 0 && val64 <= 4) {
                    uc_skip = (int)val64;
                    doc->rtf_uc_skip = uc_skip;
                } else if (strcmp(word, "u") == 0 && has_num) {
                    int64_t raw_cp = (val64 < 0) ? (val64 + 65536LL) : val64;
                    uint32_t ucp = 0xFFFDU;
                    if (raw_cp > 0 && raw_cp <= 0x10FFFFLL &&
                        !(raw_cp >= 0xD800LL && raw_cp <= 0xDFFFLL)) {
                        ucp = (uint32_t)raw_cp;
                    }
                    cp_buf[n_cps] = ucp; off_buf[n_cps++] = cur_start + (uint32_t)b0;
                    for (int sk = 0; sk < uc_skip && p < got; ) {
                        if (raw[p] == '\r' || raw[p] == '\n') { p++; continue; }
                        if (raw[p] == '\\' && p + 3 < got && raw[p + 1] == '\'') p += 4;
                        else p++;
                        sk++;
                    }
                }
                continue;
            }

            if (c >= 0x80U) {
                p = b0;
                uint32_t cp = pp_encoding_next_cp(PP_ENC_UTF8, raw, got, &p);
                cp_buf[n_cps] = cp; off_buf[n_cps++] = cur_start + (uint32_t)b0;
            } else {
                cp_buf[n_cps] = c; off_buf[n_cps++] = cur_start + (uint32_t)b0;
            }
        }

        const uint32_t chunk_win_end = (cur_start + got >= doc->file_size && p >= got)
            ? doc->file_size
            : (cur_start + (uint32_t)p);

        doc->block_count = 0;
        size_t i = 0;
        while (i < n_cps && doc->block_count < EPUB_MAX_BLOCKS) {
            while (i < n_cps && (cp_buf[i] == '\n' || cp_buf[i] == ' ')) i++;
            if (i >= n_cps) break;
            size_t ps = i;
            while (i < n_cps && cp_buf[i] != '\n') i++;
            size_t plen = i - ps;
            if (plen > 0) {
                pp_rich_block_t *blk = doc_push_block(doc);
                if (!blk) break;
                blk->kind = match_chinese_chapter_heading(cp_buf + ps, plen) ? PP_BLK_HEADING : PP_BLK_PARAGRAPH;
                blk->src_offset      = off_buf[ps];
                blk->src_end_offset  = (i < n_cps) ? off_buf[i] : chunk_win_end;
                blk->codepoints      = cp_buf + ps;
                blk->cp_byte_offsets = off_buf + ps;
                blk->cp_count        = (uint32_t)plen;
            }
        }
        while (i < n_cps && (cp_buf[i] == '\n' || cp_buf[i] == ' ')) i++;
        final_win_end = (i < n_cps) ? off_buf[i] : chunk_win_end;

        if (doc->block_count > 0) {
            for (uint16_t b = 0; b + 1U < doc->block_count; ++b) {
                doc->blocks[b].src_end_offset = doc->blocks[b + 1U].src_offset;
            }
            doc->blocks[doc->block_count - 1U].src_end_offset = final_win_end;
            break;
        }
        if (p == 0) break;
        cur_start += (uint32_t)p;
    }

    doc->stream_win_valid    = (doc->block_count > 0);
    doc->stream_win_start    = start_byte;
    doc->stream_win_end      = final_win_end;
    doc->stream_win_unwrap   = false;
    doc->stream_win_pool_gen = ++s_chapter_pool_gen;
    invalidate_prefetch(doc);
    return doc->block_count > 0;
}

/* ---- 统一 Spine 分发与元数据快探 / Unified Spine Dispatcher & Metadata Peek ---- */

static bool book_load_spine_section(pp_book_doc_t *doc, uint16_t spine_idx) {
    if (!doc || spine_idx >= doc->spine_count || !s_arenas) return false;
    if (doc->spine_ready && doc->loaded_spine == spine_idx &&
        doc->stream_win_pool_gen == s_chapter_pool_gen) {
        return true;
    }
    if (!ensure_doc_fp(doc)) return false;

    bool ok = false;
    switch (doc->fmt) {
        case PP_FMT_EPUB: ok = epub_load_spine(doc, spine_idx); break;
        case PP_FMT_CBZ:  ok = cbz_load_spine(doc, spine_idx);  break;
        case PP_FMT_FB2:  ok = fb2_load_spine(doc, spine_idx);  break;
        case PP_FMT_MOBI: ok = mobi_load_spine(doc, spine_idx); break;
        case PP_FMT_HTML: ok = html_load_spine(doc, spine_idx); break;
        default: return false;
    }
    if (ok) {
        doc->loaded_spine        = spine_idx;
        doc->spine_ready         = true;
        doc->stream_win_pool_gen = ++s_chapter_pool_gen;
        invalidate_prefetch(doc);
    }
    return ok;
}

bool pp_book_peek_metadata(const char *path, char *out_title, size_t title_cap,
                           char *out_author, size_t author_cap) {
    if (out_title && title_cap) out_title[0] = '\0';
    if (out_author && author_cap) out_author[0] = '\0';
    if (!path || !s_arenas || !s_arenas->epub_inflate_pool) return false;

    pp_book_format_t fmt = pp_book_detect_format(path);
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long sz = ftell(fp);
    if (sz < 16) { fclose(fp); return false; }

    bool ok = false;
    if (fmt == PP_FMT_EPUB) {
        epub_zip_entry_t *ents = NULL;
        char *names = NULL;
        uint16_t zcount = 0;
        if (epub_zip_parse_cd(fp, (uint32_t)sz, &ents, &names, &zcount)) {
            char opf_path[PP_MAX_PATH];
            uint8_t *opf_buf = NULL;
            size_t opf_len = 0;
            bool opf_heap = false;
            if (epub_load_opf_xml(fp, ents, names, zcount,
                                  s_arenas->epub_inflate_pool, s_arenas->epub_inflate_cap,
                                  opf_path, sizeof(opf_path), &opf_buf, &opf_len, &opf_heap)) {
                const char *xml = (const char *)opf_buf;
                if (out_title && title_cap) {
                    extract_xml_tag_text(xml, "<dc:title", "</dc:title>", out_title, title_cap);
                    if (!out_title[0]) extract_xml_tag_text(xml, "<title", "</title>", out_title, title_cap);
                }
                if (out_author && author_cap) {
                    extract_xml_tag_text(xml, "<dc:creator", "</dc:creator>", out_author, author_cap);
                }
                ok = (out_title && out_title[0] != '\0') || (out_author && out_author[0] != '\0');
                if (opf_heap) hal_psram_free(opf_buf);
            }
            hal_psram_free(ents);
            hal_psram_free(names);
        }
    } else if (fmt == PP_FMT_MOBI) {
        ok = mobi_parse_header_internal(fp, (uint32_t)sz, out_title, title_cap,
                                        out_author, author_cap, NULL) &&
             ((out_title && out_title[0] != '\0') || (out_author && out_author[0] != '\0'));
    } else if (fmt == PP_FMT_FB2 || fmt == PP_FMT_HTML) {
        const size_t hdr_cap = 4096U;
        uint8_t *hdr = (uint8_t *)hal_psram_alloc(hdr_cap);
        if (hdr && fseek(fp, 0, SEEK_SET) == 0) {
            size_t n = fread(hdr, 1, hdr_cap - 1U, fp);
            hdr[n] = '\0';
            if (fmt == PP_FMT_FB2 && n >= 4 && le32(hdr) == 0x04034B50U) {
                epub_zip_entry_t *ents = NULL;
                char *names = NULL;
                uint16_t zc = 0;
                if (epub_zip_parse_cd(fp, (uint32_t)sz, &ents, &names, &zc) && zc > 0) {
                    size_t xl = 0;
                    if (epub_zip_extract_to(fp, &ents[0], s_arenas->epub_inflate_pool,
                                            s_arenas->epub_inflate_cap - 1, &xl)) {
                        s_arenas->epub_inflate_pool[xl] = '\0';
                        extract_xml_tag_text((const char *)s_arenas->epub_inflate_pool,
                                             "<book-title", "</book-title>", out_title, title_cap);
                    }
                    hal_psram_free(ents);
                    hal_psram_free(names);
                }
            } else if (fmt == PP_FMT_FB2) {
                extract_xml_tag_text((const char *)hdr, "<book-title", "</book-title>", out_title, title_cap);
                if (out_author && author_cap) {
                    char fn[32] = { 0 }, ln[32] = { 0 };
                    extract_xml_tag_text((const char *)hdr, "<first-name", "</first-name>", fn, sizeof(fn));
                    extract_xml_tag_text((const char *)hdr, "<last-name", "</last-name>", ln, sizeof(ln));
                    if (ln[0] && fn[0]) snprintf(out_author, author_cap, "%s%s", ln, fn);
                    else if (ln[0]) snprintf(out_author, author_cap, "%s", ln);
                    else if (fn[0]) snprintf(out_author, author_cap, "%s", fn);
                }
            } else {
                extract_xml_tag_text((const char *)hdr, "<title", "</title>", out_title, title_cap);
            }
            ok = (out_title && out_title[0] != '\0') || (out_author && out_author[0] != '\0');
        }
        hal_psram_free(hdr);
    } else if (fmt == PP_FMT_MD) {
        char head[1024];
        if (fseek(fp, 0, SEEK_SET) == 0) {
            size_t n = fread(head, 1, sizeof(head) - 1, fp);
            head[n] = '\0';
            const char *tp = strstr(head, "title:");
            if (tp && tp < head + 256 && out_title && title_cap) {
                tp += 6;
                while (*tp == ' ' || *tp == '"' || *tp == '\'') tp++;
                size_t o = 0;
                while (*tp && *tp != '\n' && *tp != '\r' && *tp != '"' && *tp != '\'' && o + 1 < title_cap) {
                    out_title[o++] = *tp++;
                }
                out_title[o] = '\0';
            } else if (head[0] == '#' && head[1] == ' ' && out_title && title_cap) {
                const char *hp = head + 2;
                size_t o = 0;
                while (*hp && *hp != '\n' && *hp != '\r' && o + 1 < title_cap) out_title[o++] = *hp++;
                out_title[o] = '\0';
            }
            const char *ap = strstr(head, "author:");
            if (ap && ap < head + 384 && out_author && author_cap) {
                ap += 7;
                while (*ap == ' ' || *ap == '"' || *ap == '\'') ap++;
                size_t o = 0;
                while (*ap && *ap != '\n' && *ap != '\r' && *ap != '"' && *ap != '\'' && o + 1 < author_cap) {
                    out_author[o++] = *ap++;
                }
                out_author[o] = '\0';
            }
            ok = out_title && out_title[0] != '\0';
        }
    }
    fclose(fp);
    return ok;
}

bool pp_epub_peek_metadata(const char *path, char *out_title, size_t title_cap,
                           char *out_author, size_t author_cap) {
    return pp_book_peek_metadata(path, out_title, title_cap, out_author, author_cap);
}

/* ---- 公开打开/关闭与双向翻页调度接口 / Public Document Lifecycle & Navigation ---- */

static uint32_t skip_md_frontmatter(FILE *fp, uint32_t bom_len, char *out_title, size_t title_cap) {
    char buf[1024];
    if (fseek(fp, (long)bom_len, SEEK_SET) != 0) return bom_len;
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    if (n < 8 || strncmp(buf, "---", 3) != 0 || (buf[3] != '\n' && buf[3] != '\r')) return bom_len;
    const char *end = strstr(buf + 4, "\n---");
    if (!end) return bom_len;
    const char *tp = strstr(buf + 4, "title:");
    if (tp && tp < end && out_title && title_cap) {
        tp += 6;
        while (*tp == ' ' || *tp == '"' || *tp == '\'') tp++;
        size_t o = 0;
        while (tp < end && *tp != '\n' && *tp != '\r' && *tp != '"' && *tp != '\'' && o + 1 < title_cap) {
            out_title[o++] = *tp++;
        }
        out_title[o] = '\0';
    }
    end += 4;
    while (*end == '\r' || *end == '\n') end++;
    return bom_len + (uint32_t)(end - buf);
}

pp_book_doc_t *pp_book_open(const char *path, const pp_config_t *cfg,
                            const pp_reading_anchor_t *opt_resume) {
    if (!path || !path[0] || !s_arenas) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    // 为图书文件流启用 8KB stdio 缓冲，降低翻页与 ZIP 随机读取时的 FATFS 扇区开销。
    // Attach an 8KB stdio buffer to reduce FATFS 512B sector reads on paging and ZIP seeks.
    (void)setvbuf(fp, NULL, _IOFBF, 8192);
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long fsz = ftell(fp);
    if (fsz <= 0) { fclose(fp); return NULL; }

    pp_book_doc_t *doc = (pp_book_doc_t *)hal_psram_alloc(sizeof(pp_book_doc_t));
    if (!doc) { fclose(fp); return NULL; }
    memset(doc, 0, sizeof(*doc));
    doc->rtf_uc_skip = 1;
    doc->fp                = fp;
    doc->file_size         = (uint32_t)fsz;
    doc->cover_zip_idx     = -1;
    doc->fb2_cover_bin_idx = -1;
    strncpy(doc->path, path, sizeof(doc->path) - 1);

    const char *slash = strrchr(path, '/');
    const char *base  = slash ? (slash + 1) : path;
    pp_book_clean_filename_title(base, doc->title, sizeof(doc->title));

    doc->fmt   = pp_book_detect_format(base);
    doc->crc32 = pp_store_book_crc32(path);

    if (!is_byte_stream_fmt(doc->fmt)) {
        snprintf(doc->badge, sizeof(doc->badge), "%s", pp_book_format_code(doc->fmt));
        bool mounted = false;
        switch (doc->fmt) {
            case PP_FMT_EPUB: mounted = epub_mount_structure(doc); break;
            case PP_FMT_CBZ:  mounted = cbz_mount_structure(doc);  break;
            case PP_FMT_FB2:  mounted = fb2_mount_structure(doc);  break;
            case PP_FMT_MOBI:
                mounted = mobi_parse_header_internal(doc->fp, doc->file_size,
                                                     NULL, 0,
                                                     doc->author, sizeof(doc->author), doc);
                break;
            case PP_FMT_HTML: mounted = html_mount_structure(doc); break;
            default: break;
        }
        if (!mounted || doc->spine_count == 0) {
            pp_book_close(doc);
            return NULL;
        }

        uint16_t init_spine = 0;
        uint16_t init_blk   = 0;
        uint32_t init_cp    = 0;
        if (opt_resume && opt_resume->spine_index < doc->spine_count) {
            init_spine = (uint16_t)opt_resume->spine_index;
            init_blk   = opt_resume->block_index;
            init_cp    = opt_resume->byte_offset;
        }
        if (!book_load_spine_section(doc, init_spine)) {
            bool recovered = false;
            for (uint16_t ns = (uint16_t)(init_spine + 1U);
                 ns < doc->spine_count && ns < (uint16_t)(init_spine + 9U); ++ns) {
                if (book_load_spine_section(doc, ns)) {
                    init_spine = ns;
                    init_blk   = 0;
                    init_cp    = 0;
                    recovered  = true;
                    break;
                }
            }
            if (!recovered) {
                pp_book_close(doc);
                return NULL;
            }
        }
        if (init_blk >= doc->block_count) { init_blk = 0; init_cp = 0; }
        else if (init_cp >= doc->blocks[init_blk].cp_count) { init_cp = 0; }
        doc->cur_block_idx   = init_blk;
        doc->cur_cp_in_block = init_cp;
    } else {
        const size_t sample_cap = 4096U;
        uint8_t *sample = (uint8_t *)hal_psram_alloc(sample_cap);
        if (!sample) {
            pp_book_close(doc);
            return NULL;
        }
        size_t slen = 0;
        if (fseek(doc->fp, 0, SEEK_SET) == 0) slen = fread(sample, 1, sample_cap, doc->fp);
        size_t bom = 0;
        doc->txt_enc     = (doc->fmt == PP_FMT_RTF) ? PP_ENC_UTF8 : pp_encoding_detect(sample, slen, &bom);
        if (doc->fmt == PP_FMT_RTF && slen > 4U) {
            // 预扫 RTF 头部顶层 \ucN（如 Word/WPS 中文 RTF 常见 \uc2），防止恢复进度或滑窗重载丢失跳过计数。
            // Pre-scan RTF header for default \ucN (e.g. \uc2 in CJK RTF) so mid-book resume keeps it.
            int depth = 0;
            for (size_t i = 0; i + 3 < slen; ++i) {
                if (sample[i] == '\\' && (sample[i + 1] == '\\' || sample[i + 1] == '{' || sample[i + 1] == '}')) {
                    i++;
                    continue;
                }
                if (sample[i] == '{') { depth++; continue; }
                if (sample[i] == '}') { if (depth > 0) depth--; continue; }
                if (depth <= 1 && sample[i] == '\\' && sample[i + 1] == 'u' && sample[i + 2] == 'c' &&
                    isdigit((unsigned char)sample[i + 3])) {
                    int v = sample[i + 3] - '0';
                    if (v >= 0 && v <= 4) doc->rtf_uc_skip = v;
                }
            }
        }
        hal_psram_free(sample);
        doc->txt_bom_len = (uint32_t)bom;
        if (doc->fmt == PP_FMT_MD) {
            doc->txt_bom_len = skip_md_frontmatter(doc->fp, doc->txt_bom_len, NULL, 0);
            snprintf(doc->badge, sizeof(doc->badge), "MD · %s", pp_encoding_name(doc->txt_enc));
        } else if (doc->fmt == PP_FMT_RTF) {
            snprintf(doc->badge, sizeof(doc->badge), "RTF");
        } else {
            snprintf(doc->badge, sizeof(doc->badge), "TXT · %s", pp_encoding_name(doc->txt_enc));
        }

        if (doc->fmt == PP_FMT_RTF) {
            doc_reset_chapters(doc);
            pp_chapter_entry_t *ce0 = doc_push_chapter(doc);
            if (ce0) {
                strncpy(ce0->title, "正文", sizeof(ce0->title) - 1);
                ce0->offset_or_spine = 0;
            }
        } else {
            stream_scan_chapters(doc);
        }

        doc->cur_byte_off = (opt_resume && opt_resume->byte_offset >= doc->txt_bom_len &&
                             opt_resume->byte_offset < doc->file_size)
            ? opt_resume->byte_offset
            : doc->txt_bom_len;
    }
    (void)cfg;
    return doc;
}

void pp_book_close(pp_book_doc_t *doc) {
    if (!doc) return;
    if (doc->fp) fclose(doc->fp);
    if (doc->zip_entries) hal_psram_free(doc->zip_entries);
    if (doc->zip_names) hal_psram_free(doc->zip_names);
    if (doc->zip_ht) hal_psram_free(doc->zip_ht);
    if (doc->mobi_rec_offs) hal_psram_free(doc->mobi_rec_offs);
    if (doc->sec_spans) hal_psram_free(doc->sec_spans);
    if (doc->blocks) hal_psram_free(doc->blocks);
    if (doc->chapters) hal_psram_free(doc->chapters);
    if (doc->chapter_frag_pool) hal_psram_free(doc->chapter_frag_pool);
    if (doc->chapter_frag_off) hal_psram_free(doc->chapter_frag_off);
    if (doc->chapter_frag_block) hal_psram_free(doc->chapter_frag_block);
    if (doc->prefetch_page) hal_psram_free(doc->prefetch_page);
    hal_psram_free(doc);
}

void pp_book_suspend_file(pp_book_doc_t *doc) {
    if (!doc) return;
    if (doc->fp) {
        fclose(doc->fp);
        doc->fp = NULL;
    }
}

bool pp_book_resume_file(pp_book_doc_t *doc) {
    return ensure_doc_fp(doc);
}

static bool load_stream_window(pp_book_doc_t *doc, uint32_t byte_off, const pp_config_t *cfg) {
    if (doc->fmt == PP_FMT_MD)  return md_load_window_blocks(doc, byte_off);
    if (doc->fmt == PP_FMT_RTF) return rtf_load_window_blocks(doc, byte_off);
    bool unwrap = (cfg->cjk_enhance_mode == PP_CJK_FULL_ENHANCE) && cfg->style.txt_unwrap_hard_breaks;
    return txt_load_window_blocks(doc, byte_off, unwrap);
}

// 在已缓存的字节流窗口内零磁盘 I/O 定位目标偏移对应的 (block_idx, cp_idx)。
// Locate (block_idx, cp_idx) inside the cached stream window with zero disk I/O.
static bool locate_in_cached_stream_window(const pp_book_doc_t *doc, uint32_t byte_off,
                                           const pp_config_t *cfg,
                                           uint16_t *out_blk, uint32_t *out_cp) {
    if (!doc || !cfg || !doc->stream_win_valid || doc->block_count == 0) return false;
    if (doc->stream_win_pool_gen != s_chapter_pool_gen) return false;
    if (doc->fmt == PP_FMT_TXT) {
        bool unwrap = (cfg->cjk_enhance_mode == PP_CJK_FULL_ENHANCE) && cfg->style.txt_unwrap_hard_breaks;
        if (unwrap != doc->stream_win_unwrap) return false;
    }
    if (byte_off < doc->stream_win_start) return false;
    // 若窗口未抵文件尾，至少保留 6KB 尾部余量以确保能完整排满一页（双栏/小字号），否则触发滑窗。
    // Require >=6KB trailing buffer when window doesn't reach EOF so a full page always fits.
    if (doc->stream_win_end < doc->file_size &&
        (byte_off >= doc->stream_win_end || (doc->stream_win_end - byte_off) < 6144U)) {
        return false;
    }
    if (byte_off >= doc->stream_win_end) return false;

    for (uint16_t b = 0; b < doc->block_count; ++b) {
        const pp_rich_block_t *blk = &doc->blocks[b];
        if (blk->cp_count == 0 || !blk->cp_byte_offsets) {
            // 避免丢弃无码点块（如 Markdown PP_BLK_HR），按块起止字节区间命中。
            // Preserve zero-codepoint blocks (e.g. Markdown PP_BLK_HR) by matching their byte span.
            uint32_t end_off = (blk->src_end_offset > blk->src_offset)
                ? blk->src_end_offset : (blk->src_offset + 1U);
            if (byte_off < end_off) {
                if (out_blk) *out_blk = b;
                if (out_cp)  *out_cp  = 0;
                return true;
            }
            continue;
        }
        uint32_t last_off = blk->cp_byte_offsets[blk->cp_count - 1U];
        if (last_off < byte_off) continue;
        // 在块内二分查找首个 >= byte_off 的码点。/ Binary search first cp with offset >= byte_off.
        uint32_t lo = 0, hi = blk->cp_count;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            if (blk->cp_byte_offsets[mid] < byte_off) lo = mid + 1U;
            else hi = mid;
        }
        if (lo < blk->cp_count) {
            if (out_blk) *out_blk = b;
            if (out_cp)  *out_cp  = lo;
            return true;
        }
    }
    return false;
}

static bool ensure_stream_window_at(pp_book_doc_t *doc, uint32_t byte_off, const pp_config_t *cfg,
                                    uint16_t *out_blk, uint32_t *out_cp) {
    if (locate_in_cached_stream_window(doc, byte_off, cfg, out_blk, out_cp)) {
        return true;
    }
    // TXT / MD 滑窗重载若恰好落在段落中间，向前搜索至本段段首换行符再装窗，
    // 保证定位落在该段的 c_idx > 0，彻底消除每 ~26KB 页首多出 2em 伪缩进的问题。
    // When reloading a TXT/MD window mid-paragraph, back up to the preceding newline so
    // locate_in_cached_stream_window lands at c_idx > 0 (preventing spurious 2em indents).
    if ((doc->fmt == PP_FMT_TXT || doc->fmt == PP_FMT_MD) &&
        byte_off > doc->txt_bom_len && ensure_doc_fp(doc)) {
        uint32_t lb = (byte_off - doc->txt_bom_len > 2048U) ? (byte_off - 2048U) : doc->txt_bom_len;
        if (doc->txt_enc == PP_ENC_UTF16_LE || doc->txt_enc == PP_ENC_UTF16_BE) {
            if (((lb - doc->txt_bom_len) & 1U) != 0) lb++;
        }
        size_t len = (byte_off > lb) ? (size_t)(byte_off - lb) : 0U;
        if (len > 0 && len <= 2048U && fseek(doc->fp, (long)lb, SEEK_SET) == 0) {
            uint8_t *pbuf = (uint8_t *)hal_psram_alloc(len);
            if (pbuf) {
                uint32_t para_start = byte_off;
                if (fread(pbuf, 1, len, doc->fp) == len) {
                    if (doc->txt_enc == PP_ENC_UTF16_LE || doc->txt_enc == PP_ENC_UTF16_BE) {
                        for (size_t i = (len & ~1U); i >= 2; i -= 2) {
                            uint16_t u = (doc->txt_enc == PP_ENC_UTF16_LE)
                                ? le16(pbuf + i - 2) : be16(pbuf + i - 2);
                            if (u == 0x000AU) { para_start = lb + (uint32_t)i; break; }
                        }
                    } else {
                        for (size_t i = len; i > 0; --i) {
                            if (pbuf[i - 1] == '\n') { para_start = lb + (uint32_t)i; break; }
                        }
                    }
                    if (para_start == byte_off) {
                        if (lb == doc->txt_bom_len) {
                            para_start = doc->txt_bom_len;
                        } else {
                            // 前 2KB 内均无换行符说明处于超长自然段中段：仅回退 32 字节对齐码点，
                            // 既保证装满后续 ~26KB 窗口，又让定位落在 c_idx > 0 杜绝伪造 2em 缩进。
                            // No newline in preceding 2KB means mid-long-paragraph: back up 32B aligned
                            // so c_idx > 0 (suppressing false 2em indent) while keeping ~26KB forward.
                            uint32_t back = (byte_off > doc->txt_bom_len + 32U)
                                ? (byte_off - 32U) : doc->txt_bom_len;
                            para_start = align_offset_to_encoding(doc, back);
                        }
                    }
                }
                hal_psram_free(pbuf);
                if (para_start < byte_off && load_stream_window(doc, para_start, cfg)) {
                    if (locate_in_cached_stream_window(doc, byte_off, cfg, out_blk, out_cp)) {
                        return true;
                    }
                }
            }
        }
    }
    if (!load_stream_window(doc, byte_off, cfg)) return false;
    if (out_blk) *out_blk = 0;
    if (out_cp)  *out_cp  = 0;
    return true;
}

static void push_history_item(pp_book_doc_t *doc, uint32_t spine_idx,
                              uint16_t block_idx, uint32_t cp_idx, uint32_t byte_off) {
    page_hist_item_t item = {
        .block_idx = block_idx,
        .cp_idx    = cp_idx,
        .byte_off  = byte_off,
        .spine_idx = spine_idx,
    };
    if (doc->hist_top > 0) {
        const page_hist_item_t *top = &doc->history[doc->hist_top - 1];
        if (top->spine_idx == item.spine_idx && top->block_idx == item.block_idx &&
            top->cp_idx == item.cp_idx && top->byte_off == item.byte_off) {
            return;
        }
    }
    if (doc->hist_top >= PP_BOOK_HISTORY_DEPTH) {
        memmove(&doc->history[0], &doc->history[1],
                (PP_BOOK_HISTORY_DEPTH - 1) * sizeof(doc->history[0]));
        doc->hist_top = PP_BOOK_HISTORY_DEPTH - 1;
    }
    doc->history[doc->hist_top++] = item;
}

static void push_history(pp_book_doc_t *doc) {
    push_history_item(doc, doc->loaded_spine, doc->cur_block_idx, doc->cur_cp_in_block, doc->cur_byte_off);
}

bool pp_book_layout_current(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                            const pp_config_t *cfg, pp_typeset_page_t *out_page) {
    if (!doc || !cfg || !out_page) return false;
    invalidate_prefetch(doc);

    if (is_byte_stream_fmt(doc->fmt)) {
        uint16_t sb = 0;
        uint32_t sc = 0;
        if (!ensure_stream_window_at(doc, doc->cur_byte_off, cfg, &sb, &sc)) return false;
        doc->cur_block_idx   = sb;
        doc->cur_cp_in_block = sc;
        if (!pp_typeset_layout_page(doc->blocks, doc->block_count, sb, sc,
                                    canvas_w, canvas_h, cfg, out_page)) {
            return false;
        }
        // 若复用窗口时恰巧耗尽块流但未抵文件尾，自动从 cur_byte_off 重新加载整窗排满本页。
        // If reusing a window ran out of blocks before EOF, reload fresh from cur_byte_off.
        if (!out_page->has_more && doc->stream_win_end < doc->file_size && (sb > 0 || sc > 0)) {
            doc->stream_win_valid = false;
            if (!ensure_stream_window_at(doc, doc->cur_byte_off, cfg, &sb, &sc)) return false;
            doc->cur_block_idx   = sb;
            doc->cur_cp_in_block = sc;
            if (!pp_typeset_layout_page(doc->blocks, doc->block_count, sb, sc,
                                        canvas_w, canvas_h, cfg, out_page)) {
                return false;
            }
        }
        out_page->has_more = (out_page->next_offset < doc->file_size);
    } else {
        if (!book_load_spine_section(doc, doc->loaded_spine)) return false;
        if (!pp_typeset_layout_page(doc->blocks, doc->block_count,
                                    doc->cur_block_idx, doc->cur_cp_in_block,
                                    canvas_w, canvas_h, cfg, out_page)) {
            return false;
        }
    }
    doc->last_laid_page = *out_page;
    doc->has_last_page  = true;
    return true;
}

bool pp_book_prefetch_next(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                           const pp_config_t *cfg) {
    if (!doc || !cfg || !doc->has_last_page || doc->fmt == PP_FMT_CBZ) return false;
    const uint32_t cfg_hash = hash_layout_cfg(cfg);

    if (doc->prefetch_valid &&
        doc->prefetch_w == canvas_w && doc->prefetch_h == canvas_h &&
        doc->prefetch_cfg_hash == cfg_hash &&
        doc->prefetch_from_spine == doc->loaded_spine &&
        doc->prefetch_from_blk == doc->cur_block_idx &&
        doc->prefetch_from_cp == doc->cur_cp_in_block &&
        doc->prefetch_from_byte == doc->cur_byte_off) {
        return true; // 已经预取就绪 / Already prefetched for current page
    }

    if (!doc->prefetch_page) {
        doc->prefetch_page = (pp_typeset_page_t *)hal_psram_alloc(sizeof(pp_typeset_page_t));
        if (!doc->prefetch_page) return false;
    }

    uint16_t target_blk = 0;
    uint32_t target_cp  = 0;
    uint32_t target_byte = doc->cur_byte_off;

    if (is_byte_stream_fmt(doc->fmt)) {
        uint32_t next_off = doc->last_laid_page.next_offset;
        if (next_off >= doc->file_size || next_off <= doc->cur_byte_off) return false;
        // 仅当下一页仍在当前内存窗口内时做零磁盘预排，不覆盖当前页的块引用。
        // Only prefetch inside the active stream window so current page blocks remain intact.
        if (!locate_in_cached_stream_window(doc, next_off, cfg, &target_blk, &target_cp)) {
            return false;
        }
        target_byte = next_off;
    } else {
        if (!doc->last_laid_page.has_more || !doc->spine_ready ||
            doc->stream_win_pool_gen != s_chapter_pool_gen) {
            return false;
        }
        target_blk = doc->last_laid_page.next_block_idx;
        target_cp  = doc->last_laid_page.next_cp_in_block;
    }

    if (!pp_typeset_layout_page(doc->blocks, doc->block_count, target_blk, target_cp,
                                canvas_w, canvas_h, cfg, doc->prefetch_page)) {
        doc->prefetch_valid = false;
        return false;
    }
    if (is_byte_stream_fmt(doc->fmt)) {
        if (!doc->prefetch_page->has_more && doc->stream_win_end < doc->file_size) {
            doc->prefetch_valid = false;
            return false;
        }
        doc->prefetch_page->has_more = (doc->prefetch_page->next_offset < doc->file_size);
    }

    // 预热下一页所有字形到双区 2-Way 字体缓存，确保翻页按下即直绘！
    // Warm all next-page glyphs into the dual-bank 2-way font cache for instant draw on turn!
    pp_glyph_t warm_g;
    for (uint16_t i = 0; i < doc->prefetch_page->glyph_count; ++i) {
        const pp_placed_glyph_t *pg = &doc->prefetch_page->glyphs[i];
        (void)pp_font_get_glyph((pp_font_role_t)pg->role, pg->font_size_px,
                                cfg->style.weight_level, cfg->style.contrast_mode,
                                pg->codepoint, &warm_g);
    }

    doc->prefetch_w          = canvas_w;
    doc->prefetch_h          = canvas_h;
    doc->prefetch_cfg_hash   = cfg_hash;
    doc->prefetch_from_spine = doc->loaded_spine;
    doc->prefetch_from_blk   = doc->cur_block_idx;
    doc->prefetch_from_cp    = doc->cur_cp_in_block;
    doc->prefetch_from_byte  = doc->cur_byte_off;
    doc->prefetch_to_blk     = target_blk;
    doc->prefetch_to_cp      = target_cp;
    doc->prefetch_to_byte    = target_byte;
    doc->prefetch_valid      = true;
    return true;
}

bool pp_book_next_page(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                       const pp_config_t *cfg, pp_typeset_page_t *out_page) {
    if (!doc || !cfg || !out_page) return false;
    if (!doc->has_last_page && !pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page)) {
        return false;
    }

    // 空闲预取快路径：0 ms 排版 + 0 磁盘 I/O 直接交付已预热字形的下一页！
    // Idle-prefetch fast path: deliver pre-laid-out & glyph-warmed next page in O(1)!
    if (doc->prefetch_valid && doc->prefetch_page &&
        doc->prefetch_w == canvas_w && doc->prefetch_h == canvas_h &&
        doc->prefetch_cfg_hash == hash_layout_cfg(cfg) &&
        doc->prefetch_from_spine == doc->loaded_spine &&
        doc->prefetch_from_blk == doc->cur_block_idx &&
        doc->prefetch_from_cp == doc->cur_cp_in_block &&
        doc->prefetch_from_byte == doc->cur_byte_off) {
        push_history(doc);
        if (is_byte_stream_fmt(doc->fmt)) {
            doc->cur_byte_off = doc->prefetch_to_byte;
        }
        doc->cur_block_idx   = doc->prefetch_to_blk;
        doc->cur_cp_in_block = doc->prefetch_to_cp;
        *out_page            = *doc->prefetch_page;
        doc->last_laid_page  = *out_page;
        doc->has_last_page   = true;
        doc->prefetch_valid  = false;
        return true;
    }
    invalidate_prefetch(doc);

    const uint32_t old_byte_off = doc->cur_byte_off;
    const uint16_t old_spine    = doc->loaded_spine;
    const uint16_t old_blk      = doc->cur_block_idx;
    const uint32_t old_cp       = doc->cur_cp_in_block;

    if (is_byte_stream_fmt(doc->fmt)) {
        uint32_t next_off = doc->last_laid_page.next_offset;
        if (next_off >= doc->file_size || next_off <= doc->cur_byte_off) return false;
        doc->cur_byte_off = next_off;
        if (!pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page)) {
            doc->cur_byte_off    = old_byte_off;
            doc->cur_block_idx   = old_blk;
            doc->cur_cp_in_block = old_cp;
            return false;
        }
        push_history_item(doc, old_spine, old_blk, old_cp, old_byte_off);
        return true;
    }

    if (doc->last_laid_page.has_more) {
        doc->cur_block_idx   = doc->last_laid_page.next_block_idx;
        doc->cur_cp_in_block = doc->last_laid_page.next_cp_in_block;
        if (!pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page)) {
            doc->cur_block_idx   = old_blk;
            doc->cur_cp_in_block = old_cp;
            return false;
        }
        push_history_item(doc, old_spine, old_blk, old_cp, old_byte_off);
        return true;
    }

    if (doc->loaded_spine + 1U < doc->spine_count) {
        for (uint16_t ns = (uint16_t)(old_spine + 1U); ns < doc->spine_count; ++ns) {
            if (!book_load_spine_section(doc, ns)) continue;
            doc->cur_block_idx   = 0;
            doc->cur_cp_in_block = 0;
            if (pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page)) {
                push_history_item(doc, old_spine, old_blk, old_cp, old_byte_off);
                return true;
            }
        }
        if (doc->loaded_spine != old_spine) (void)book_load_spine_section(doc, old_spine);
        doc->cur_block_idx   = old_blk;
        doc->cur_cp_in_block = old_cp;
        return false;
    }
    return false;
}

bool pp_book_prev_page(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                       const pp_config_t *cfg, pp_typeset_page_t *out_page) {
    if (!doc || !cfg || !out_page) return false;
    invalidate_prefetch(doc);

    if (doc->hist_top > 0) {
        page_hist_item_t prev = doc->history[--doc->hist_top];
        if (is_byte_stream_fmt(doc->fmt)) {
            doc->cur_byte_off = prev.byte_off;
        } else {
            if (!book_load_spine_section(doc, (uint16_t)prev.spine_idx)) return false;
            doc->cur_block_idx   = prev.block_idx;
            doc->cur_cp_in_block = prev.cp_idx;
        }
        return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
    }

    if (is_byte_stream_fmt(doc->fmt)) {
        if (doc->cur_byte_off <= doc->txt_bom_len) return false;
        // 复用 prefetch_page 作为试排暂存缓冲，避免每次回翻重复分配 48KB PSRAM。
        // Reuse prefetch_page as scratch buffer to avoid 48 KB alloc/free on every prev-page walk.
        bool own_trial = false;
        pp_typeset_page_t *trial = doc->prefetch_page;
        if (trial) {
            doc->prefetch_valid = false;
        } else {
            trial = (pp_typeset_page_t *)hal_psram_alloc(sizeof(pp_typeset_page_t));
            own_trial = true;
        }
        if (!trial) return false;

        uint32_t lookback = (doc->fmt == PP_FMT_RTF) ? 16384U : 8192U;
        uint32_t best_prev = doc->txt_bom_len;
        for (int widen = 0; widen < 3; ++widen) {
            uint32_t back = (doc->cur_byte_off - doc->txt_bom_len > lookback)
                ? (doc->cur_byte_off - lookback) : doc->txt_bom_len;
            if (back > doc->txt_bom_len && doc->fmt != PP_FMT_RTF) {
                back = align_offset_to_encoding(doc, back);
                if (back >= doc->cur_byte_off) back = doc->txt_bom_len;
            }
            if (back > doc->txt_bom_len && doc->fmt != PP_FMT_RTF &&
                ensure_doc_fp(doc) && fseek(doc->fp, (long)back, SEEK_SET) == 0) {
                uint8_t scan_nl[256];
                size_t n = fread(scan_nl, 1, sizeof(scan_nl), doc->fp);
                if (doc->txt_enc == PP_ENC_UTF16_LE || doc->txt_enc == PP_ENC_UTF16_BE) {
                    // UTF-16 按 2 字节码元扫描 0x000A，防止落到奇数偏移导致整书乱码。
                    // Scan 2-byte UTF-16 code units for 0x000A so offset stays 2-byte aligned.
                    for (size_t i = 0; i + 1 < n; i += 2) {
                        uint16_t u = (doc->txt_enc == PP_ENC_UTF16_LE) ? le16(scan_nl + i) : be16(scan_nl + i);
                        if (u == 0x000AU && back + (uint32_t)(i + 2) < doc->cur_byte_off) {
                            back += (uint32_t)(i + 2);
                            break;
                        }
                    }
                } else {
                    for (size_t i = 0; i < n; ++i) {
                        if (scan_nl[i] == '\n' && back + (uint32_t)(i + 1) < doc->cur_byte_off) {
                            back += (uint32_t)(i + 1);
                            break;
                        }
                    }
                }
            }

            uint32_t probe = back;
            best_prev = back;
            int steps = 0;
            for (int guard = 0; guard < 128 && probe < doc->cur_byte_off; ++guard) {
                best_prev = probe;
                uint16_t sb = 0;
                uint32_t sc = 0;
                if (!ensure_stream_window_at(doc, probe, cfg, &sb, &sc)) break;
                if (!pp_typeset_layout_page(doc->blocks, doc->block_count, sb, sc,
                                            canvas_w, canvas_h, cfg, trial)) break;
                if (!trial->has_more && doc->stream_win_end < doc->file_size && (sb > 0 || sc > 0)) {
                    if (!load_stream_window(doc, probe, cfg)) break;
                    if (!pp_typeset_layout_page(doc->blocks, doc->block_count, 0, 0,
                                                canvas_w, canvas_h, cfg, trial)) break;
                }
                if (trial->next_offset >= doc->cur_byte_off || trial->next_offset <= probe) break;
                probe = trial->next_offset;
                steps++;
            }
            if (steps > 0 || back <= doc->txt_bom_len) break;
            lookback *= 2U;
        }
        if (own_trial) hal_psram_free(trial);
        doc->cur_byte_off = best_prev;
        return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
    }

    uint16_t target_spine = doc->loaded_spine;
    uint16_t stop_blk     = doc->cur_block_idx;
    uint32_t stop_cp      = doc->cur_cp_in_block;
    bool to_end_of_prev   = false;

    if (stop_blk == 0 && stop_cp == 0) {
        if (target_spine == 0) return false;
        target_spine--;
        to_end_of_prev = true;
    }
    if (!book_load_spine_section(doc, target_spine)) return false;

    uint16_t b = 0, prev_b = 0;
    uint32_t c = 0, prev_c = 0;
    bool own_trial = false;
    pp_typeset_page_t *trial = doc->prefetch_page;
    if (trial) {
        doc->prefetch_valid = false;
    } else {
        trial = (pp_typeset_page_t *)hal_psram_alloc(sizeof(pp_typeset_page_t));
        own_trial = true;
    }
    if (!trial) return false;
    for (int guard = 0; guard < 4096; ++guard) {
        prev_b = b;
        prev_c = c;
        if (!pp_typeset_layout_page(doc->blocks, doc->block_count, b, c,
                                    canvas_w, canvas_h, cfg, trial)) break;
        if (!trial->has_more) break;
        if (!to_end_of_prev &&
            (trial->next_block_idx > stop_blk ||
             (trial->next_block_idx == stop_blk && trial->next_cp_in_block >= stop_cp))) {
            break;
        }
        if (trial->next_block_idx < b ||
            (trial->next_block_idx == b && trial->next_cp_in_block <= c)) {
            break;
        }
        b = trial->next_block_idx;
        c = trial->next_cp_in_block;
    }
    if (own_trial) hal_psram_free(trial);
    doc->cur_block_idx   = prev_b;
    doc->cur_cp_in_block = prev_c;
    return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
}

static void capture_jump_anchor(const pp_book_doc_t *doc, pp_jump_anchor_t *out_undo) {
    if (!doc || !out_undo) return;
    out_undo->valid       = true;
    out_undo->spine_index = doc->loaded_spine;
    out_undo->byte_offset = is_byte_stream_fmt(doc->fmt) ? doc->cur_byte_off : doc->cur_cp_in_block;
    out_undo->block_index = doc->cur_block_idx;
    snprintf(out_undo->label, sizeof(out_undo->label), "%s (%u%%)",
             pp_book_chapter_title(doc), (unsigned)pp_book_progress_pct(doc));
}

bool pp_book_jump_chapter(pp_book_doc_t *doc, int chapter_idx,
                          uint16_t canvas_w, uint16_t canvas_h,
                          const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                          pp_typeset_page_t *out_page) {
    if (!doc || !doc->chapters || chapter_idx < 0 || chapter_idx >= doc->chapter_count) return false;
    capture_jump_anchor(doc, out_undo);
    doc->hist_top = 0;

    if (is_byte_stream_fmt(doc->fmt)) {
        doc->cur_byte_off = doc->chapters[chapter_idx].offset_or_spine;
    } else {
        uint16_t sp = (uint16_t)doc->chapters[chapter_idx].offset_or_spine;
        if (!book_load_spine_section(doc, sp)) return false;
        uint16_t target_blk = 0;
        if (doc->fmt == PP_FMT_EPUB && doc->chapter_frag_block &&
            doc->chapter_frag_block[chapter_idx] < doc->block_count) {
            target_blk = doc->chapter_frag_block[chapter_idx];
        }
        doc->cur_block_idx   = target_blk;
        doc->cur_cp_in_block = 0;
    }
    return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
}

bool pp_book_jump_to_anchor(pp_book_doc_t *doc, uint32_t spine_idx,
                            uint16_t block_idx, uint32_t offset,
                            uint16_t canvas_w, uint16_t canvas_h,
                            const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                            pp_typeset_page_t *out_page) {
    if (!doc) return false;
    capture_jump_anchor(doc, out_undo);
    doc->hist_top = 0;

    if (is_byte_stream_fmt(doc->fmt)) {
        if (offset < doc->file_size) {
            doc->cur_byte_off = (offset >= doc->txt_bom_len) ? offset : doc->txt_bom_len;
        }
    } else {
        if (spine_idx >= doc->spine_count) return false;
        if (!book_load_spine_section(doc, (uint16_t)spine_idx)) return false;
        if (doc->block_count == 0) return false;
        doc->cur_block_idx   = (block_idx < doc->block_count) ? block_idx : 0;
        doc->cur_cp_in_block = (offset < doc->blocks[doc->cur_block_idx].cp_count) ? offset : 0;
    }
    return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
}

bool pp_book_step_pages(pp_book_doc_t *doc, int delta_pages,
                        uint16_t canvas_w, uint16_t canvas_h,
                        const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                        pp_typeset_page_t *out_page) {
    if (!doc || delta_pages == 0) return false;
    capture_jump_anchor(doc, out_undo);

    int steps = delta_pages > 0 ? delta_pages : -delta_pages;
    bool moved = false;
    for (int i = 0; i < steps; ++i) {
        bool ok = (delta_pages > 0)
            ? pp_book_next_page(doc, canvas_w, canvas_h, cfg, out_page)
            : pp_book_prev_page(doc, canvas_w, canvas_h, cfg, out_page);
        if (!ok) break;
        moved = true;
    }
    if (!moved) {
        if (out_undo) out_undo->valid = false;
        return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
    }
    return true;
}

bool pp_book_jump_percent(pp_book_doc_t *doc, uint8_t pct,
                          uint16_t canvas_w, uint16_t canvas_h,
                          const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                          pp_typeset_page_t *out_page) {
    if (!doc) return false;
    if (pct > 100U) pct = 100U;
    capture_jump_anchor(doc, out_undo);
    doc->hist_top = 0;

    if (is_byte_stream_fmt(doc->fmt)) {
        uint32_t span = (doc->file_size > doc->txt_bom_len) ? (doc->file_size - doc->txt_bom_len) : 0U;
        uint32_t target = doc->txt_bom_len + (uint32_t)(((uint64_t)span * pct) / 100ULL);
        if (doc->file_size > doc->txt_bom_len && target >= doc->file_size) {
            target = doc->file_size > 256U ? doc->file_size - 256U : doc->txt_bom_len;
            if (target < doc->txt_bom_len) target = doc->txt_bom_len;
        }
        // 按 UTF-8/UTF8_BOM/UTF-16LE/UTF-16BE/GB18030 编码对齐字符边界。
        // Align target byte offset to a valid character/code-unit boundary for the file's encoding.
        target = align_offset_to_encoding(doc, target);
        doc->cur_byte_off = target;
    } else {
        if (doc->spine_count == 0) return false;
        uint32_t sp = ((uint32_t)pct * (uint32_t)doc->spine_count) / 100U;
        if (sp >= doc->spine_count) sp = doc->spine_count - 1U;
        if (!book_load_spine_section(doc, (uint16_t)sp)) return false;
        // 在目标 Spine 内部根据余数微调块索引，使单章/少章 EPUB 也能平滑按百分比直跳。
        // Fine-tune block index inside the target spine for smooth seeking in few-chapter EPUBs.
        uint32_t sub_num = ((uint32_t)pct * (uint32_t)doc->spine_count) % 100U;
        uint16_t blk = (doc->block_count > 1U)
                           ? (uint16_t)((sub_num * (uint32_t)(doc->block_count - 1U)) / 100U)
                           : 0U;
        doc->cur_block_idx   = blk;
        doc->cur_cp_in_block = 0;
    }
    return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
}

static uint32_t fold_ascii_lower(uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') ? (cp + 32U) : cp;
}

static size_t encode_utf8_cp(uint32_t cp, char *dst, size_t cap) {
    if (cp < 0x80U) {
        if (cap < 1U) return 0;
        dst[0] = (char)cp;
        return 1U;
    } else if (cp < 0x800U) {
        if (cap < 2U) return 0;
        dst[0] = (char)(0xC0U | (cp >> 6));
        dst[1] = (char)(0x80U | (cp & 0x3FU));
        return 2U;
    } else if (cp < 0x10000U) {
        if (cap < 3U) return 0;
        dst[0] = (char)(0xE0U | (cp >> 12));
        dst[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        dst[2] = (char)(0x80U | (cp & 0x3FU));
        return 3U;
    } else if (cp <= 0x10FFFFU) {
        if (cap < 4U) return 0;
        dst[0] = (char)(0xF0U | (cp >> 18));
        dst[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
        dst[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        dst[3] = (char)(0x80U | (cp & 0x3FU));
        return 4U;
    }
    return 0;
}

int pp_book_search_chapter(const pp_book_doc_t *doc, const char *query_utf8,
                           pp_search_hit_t *out_hits, int max_hits) {
    if (!doc || !query_utf8 || !query_utf8[0] || !out_hits || max_hits <= 0) return 0;

    // 读取 doc->blocks 前核验共享章节池代数，若已失效则自动重载当前窗口/章节防止悬空读。
    // Verify shared chapter pool generation before reading doc->blocks; reload on staleness.
    if (doc->stream_win_pool_gen != s_chapter_pool_gen) {
        pp_book_doc_t *mdoc = (pp_book_doc_t *)doc;
        bool reloaded = false;
        if (is_byte_stream_fmt(mdoc->fmt)) {
            uint32_t start = mdoc->stream_win_valid ? mdoc->stream_win_start : mdoc->cur_byte_off;
            if (mdoc->fmt == PP_FMT_MD) reloaded = md_load_window_blocks(mdoc, start);
            else if (mdoc->fmt == PP_FMT_RTF) reloaded = rtf_load_window_blocks(mdoc, start);
            else reloaded = txt_load_window_blocks(mdoc, start, mdoc->stream_win_unwrap);
        } else {
            reloaded = book_load_spine_section(mdoc, mdoc->loaded_spine);
        }
        if (!reloaded || doc->stream_win_pool_gen != s_chapter_pool_gen) return 0;
    }

    uint32_t q_cps[32];
    size_t q_len = 0;
    const char *qp = query_utf8;
    while (*qp && q_len < 32U) {
        uint32_t cp = pp_utf8_next(&qp);
        if (cp == 0) break;
        q_cps[q_len++] = fold_ascii_lower(cp);
    }
    if (q_len == 0) return 0;

    int found = 0;
    const bool stream_fmt = is_byte_stream_fmt(doc->fmt);
    for (uint16_t bi = 0; bi < doc->block_count && found < max_hits; ++bi) {
        const pp_rich_block_t *blk = &doc->blocks[bi];
        if (!blk->codepoints || blk->cp_count < q_len) continue;
        for (size_t ci = 0; ci + q_len <= blk->cp_count && found < max_hits; ++ci) {
            bool match = true;
            for (size_t k = 0; k < q_len; ++k) {
                if (fold_ascii_lower(blk->codepoints[ci + k]) != q_cps[k]) {
                    match = false;
                    break;
                }
            }
            if (!match) continue;

            pp_search_hit_t *h = &out_hits[found++];
            memset(h, 0, sizeof(*h));
            h->spine_index = doc->loaded_spine;
            h->block_index = bi;
            h->offset      = (stream_fmt && blk->cp_byte_offsets)
                                 ? blk->cp_byte_offsets[ci]
                                 : (stream_fmt ? blk->src_offset : (uint32_t)ci);

            // 提取命中点前后上下文摘录（自动清洗换行并保留合法 UTF-8 边界）。
            // Build a clean UTF-8 context snippet around the match without splitting characters.
            size_t s0 = (ci > 8U) ? (ci - 8U) : 0U;
            size_t s1 = (ci + q_len + 18U < blk->cp_count) ? (ci + q_len + 18U) : blk->cp_count;
            size_t out_n = 0;
            if (s0 > 0U && sizeof(h->snippet) > 4U) {
                memcpy(h->snippet, "…", 3U);
                out_n = 3U;
            }
            for (size_t k = s0; k < s1 && out_n + 5U < sizeof(h->snippet); ++k) {
                uint32_t cp = blk->codepoints[k];
                if (cp == '\n' || cp == '\r' || cp == '\t') cp = ' ';
                out_n += encode_utf8_cp(cp, h->snippet + out_n, sizeof(h->snippet) - 1U - out_n);
            }
            h->snippet[out_n] = '\0';
            ci += q_len - 1U; // 避免重叠重复命中 / Avoid overlapping duplicate hits
        }
    }
    return found;
}

bool pp_book_restore_jump(pp_book_doc_t *doc, const pp_jump_anchor_t *undo,
                          uint16_t canvas_w, uint16_t canvas_h,
                          const pp_config_t *cfg, pp_typeset_page_t *out_page) {
    if (!doc || !undo || !undo->valid) return false;
    doc->hist_top = 0;
    if (is_byte_stream_fmt(doc->fmt)) {
        uint32_t off = undo->byte_offset;
        if (off < doc->txt_bom_len) off = doc->txt_bom_len;
        if (doc->file_size > 0 && off >= doc->file_size) off = doc->txt_bom_len;
        doc->cur_byte_off = off;
    } else {
        if (undo->spine_index >= doc->spine_count) return false;
        if (!book_load_spine_section(doc, (uint16_t)undo->spine_index)) return false;
        if (doc->block_count == 0) return false;
        doc->cur_block_idx   = (undo->block_index < doc->block_count) ? undo->block_index : 0;
        doc->cur_cp_in_block = (undo->byte_offset < doc->blocks[doc->cur_block_idx].cp_count)
                                   ? undo->byte_offset : 0;
    }
    return pp_book_layout_current(doc, canvas_w, canvas_h, cfg, out_page);
}

/* ---- 元数据查询与插图按需解码回调 / Metadata Queries & Lazy Image Fetcher ---- */

pp_book_format_t pp_book_format(const pp_book_doc_t *doc) { return doc ? doc->fmt : PP_FMT_TXT; }
const char *pp_book_title(const pp_book_doc_t *doc) { return doc ? doc->title : ""; }
const char *pp_book_badge(const pp_book_doc_t *doc) { return doc ? doc->badge : ""; }
int pp_book_chapter_count(const pp_book_doc_t *doc) { return doc ? doc->chapter_count : 0; }

const pp_chapter_entry_t *pp_book_get_chapter(const pp_book_doc_t *doc, int idx) {
    if (!doc || !doc->chapters || idx < 0 || idx >= doc->chapter_count) return NULL;
    return &doc->chapters[idx];
}

int pp_book_current_chapter_index(const pp_book_doc_t *doc) {
    if (!doc || !doc->chapters || doc->chapter_count == 0) return 0;

    if (is_byte_stream_fmt(doc->fmt)) {
        // 先以本页首可见偏移定位页顶所属章节；若本页顶处于上一章尾部且页中出现了新章标题，
        // 则立刻切换为页内首个新章（既消除页中切章/空行滞后，又确保同页多短章时「上一章」绝不前跳）。
        // First locate the chapter active at page top; if the page top is mid-chapter and a new
        // chapter heading appears on this page, advance immediately to the first new chapter on-page.
        uint32_t page_start = doc->cur_byte_off;
        uint32_t page_end   = page_start;
        if (doc->has_last_page) {
            if (doc->last_laid_page.start_offset > page_start) {
                page_start = doc->last_laid_page.start_offset;
                page_end   = page_start;
            }
            if (doc->last_laid_page.glyph_count > 0U) {
                uint32_t last_g_off = doc->last_laid_page.glyphs[doc->last_laid_page.glyph_count - 1U].byte_offset;
                if (last_g_off > page_end) page_end = last_g_off;
            }
        }
        int start_ch = 0;
        uint32_t start_off = 0;
        bool have_start = false;
        for (int i = 0; i < doc->chapter_count; ++i) {
            uint32_t off = doc->chapters[i].offset_or_spine;
            if (off <= page_start && (!have_start || off >= start_off)) {
                start_ch   = i;
                start_off  = off;
                have_start = true;
            }
        }
        if (have_start && start_off < doc->cur_byte_off && page_end > page_start) {
            int first_on_page = -1;
            uint32_t first_off = 0;
            for (int i = 0; i < doc->chapter_count; ++i) {
                uint32_t off = doc->chapters[i].offset_or_spine;
                if (off > page_start && off <= page_end &&
                    (first_on_page < 0 || off < first_off)) {
                    first_on_page = i;
                    first_off     = off;
                }
            }
            if (first_on_page >= 0) return first_on_page;
        }
        return start_ch;
    }

    const uint32_t cur_spine = doc->loaded_spine;
    int best = 0;
    uint32_t best_spine = 0;
    bool have_best = false;
    int same_spine_count = 0;
    for (int i = 0; i < doc->chapter_count; ++i) {
        uint32_t sp = doc->chapters[i].offset_or_spine;
        if (sp == cur_spine) same_spine_count++;
        if (sp <= cur_spine && (!have_best || sp >= best_spine)) {
            best = i;
            best_spine = sp;
            have_best = true;
        }
    }

    // 单 XHTML 文件承载多个 #fragment 章节时，按当前页起止块号精确定位当前章节。
    // When multiple EPUB TOC entries share one spine XHTML via #fragments, resolve by active page block range.
    if (doc->fmt == PP_FMT_EPUB && have_best && best_spine == cur_spine &&
        same_spine_count > 1 && doc->chapter_frag_off && doc->chapter_frag_block) {
        const uint16_t cur_blk_start = doc->cur_block_idx;
        uint16_t cur_blk_end = cur_blk_start;
        if (doc->has_last_page) {
            if (doc->last_laid_page.has_more) {
                cur_blk_end = (doc->last_laid_page.next_cp_in_block > 0U)
                    ? doc->last_laid_page.next_block_idx
                    : (doc->last_laid_page.next_block_idx > 0U
                           ? (uint16_t)(doc->last_laid_page.next_block_idx - 1U)
                           : 0U);
            } else if (doc->block_count > 0U) {
                cur_blk_end = (uint16_t)(doc->block_count - 1U);
            }
            if (cur_blk_end < cur_blk_start) cur_blk_end = cur_blk_start;
        }

        int start_ch = -1;
        uint16_t start_blk = 0;
        int first_on_spine = -1;
        for (int i = 0; i < doc->chapter_count; ++i) {
            if (doc->chapters[i].offset_or_spine != cur_spine) continue;
            if (first_on_spine < 0) first_on_spine = i;
            bool has_frag = (doc->chapter_frag_off[i] != 0xFFFFFFFFU);
            uint16_t ablk = has_frag ? doc->chapter_frag_block[i] : 0U;
            if (has_frag && ablk == 0xFFFFU) continue;
            if (ablk <= cur_blk_start && (start_ch < 0 || ablk >= start_blk)) {
                start_ch  = i;
                start_blk = ablk;
            }
        }
        if (start_ch >= 0 && start_blk < cur_blk_start && cur_blk_end > cur_blk_start) {
            int first_on_page = -1;
            uint16_t first_blk = 0;
            for (int i = 0; i < doc->chapter_count; ++i) {
                if (doc->chapters[i].offset_or_spine != cur_spine) continue;
                bool has_frag = (doc->chapter_frag_off[i] != 0xFFFFFFFFU);
                uint16_t ablk = has_frag ? doc->chapter_frag_block[i] : 0U;
                if (has_frag && ablk == 0xFFFFU) continue;
                if (ablk > cur_blk_start && ablk <= cur_blk_end &&
                    (first_on_page < 0 || ablk < first_blk)) {
                    first_on_page = i;
                    first_blk     = ablk;
                }
            }
            if (first_on_page >= 0) return first_on_page;
        }
        if (start_ch >= 0) return start_ch;
        if (first_on_spine >= 0) return first_on_spine;
    }

    return best;
}

const char *pp_book_chapter_title(const pp_book_doc_t *doc) {
    if (!doc || !doc->chapters || doc->chapter_count == 0) return "";
    return doc->chapters[pp_book_current_chapter_index(doc)].title;
}

uint8_t pp_book_progress_pct(const pp_book_doc_t *doc) {
    if (!doc) return 0;
    if (is_byte_stream_fmt(doc->fmt)) {
        if (doc->file_size == 0) return 0;
        uint32_t next = doc->has_last_page ? doc->last_laid_page.next_offset : doc->cur_byte_off;
        if (next >= doc->file_size) return 100;
        uint32_t pct = (uint32_t)(((uint64_t)doc->cur_byte_off * 100ULL) / doc->file_size);
        return (uint8_t)(pct > 99 ? 99 : pct);
    }
    if (doc->spine_count == 0) return 0;
    if (doc->loaded_spine + 1U == doc->spine_count &&
        doc->has_last_page && !doc->last_laid_page.has_more) {
        return 100;
    }
    uint32_t sub = doc->block_count > 0 ? ((doc->cur_block_idx * 100U) / doc->block_count) : 0;
    uint32_t pct = (doc->loaded_spine * 100U + sub) / doc->spine_count;
    return (uint8_t)(pct > 99 ? 99 : pct);
}

void pp_book_fill_anchor(const pp_book_doc_t *doc, pp_reading_anchor_t *out_anchor) {
    if (!doc || !out_anchor) return;
    memset(out_anchor, 0, sizeof(*out_anchor));
    out_anchor->magic      = 0x50505331U;
    out_anchor->book_crc32 = doc->crc32;
    out_anchor->file_size  = doc->file_size;
    strncpy(out_anchor->format, pp_book_format_code(doc->fmt), sizeof(out_anchor->format) - 1);
    strncpy(out_anchor->book_path, doc->path, sizeof(out_anchor->book_path) - 1);
    strncpy(out_anchor->book_title, doc->title, sizeof(out_anchor->book_title) - 1);
    strncpy(out_anchor->chapter_name, pp_book_chapter_title(doc), sizeof(out_anchor->chapter_name) - 1);
    out_anchor->spine_index  = doc->loaded_spine;
    out_anchor->block_index  = doc->cur_block_idx;
    out_anchor->byte_offset  = is_byte_stream_fmt(doc->fmt) ? doc->cur_byte_off : doc->cur_cp_in_block;
    out_anchor->progress_pct = pp_book_progress_pct(doc);
}

const char *pp_book_get_footnote(const pp_book_doc_t *doc, uint8_t fn_id) {
    if (!doc || fn_id >= doc->footnote_count) return NULL;
    return doc->footnotes[fn_id].text;
}

static bool book_fetch_image_impl(pp_book_doc_t *doc, uint16_t zip_entry_idx,
                                  uint16_t target_w, uint16_t target_h,
                                  bool binary_only, bool cover_crop,
                                  pp_decoded_image_t *out_img) {
    if (!doc || !s_arenas) return false;
    if (!ensure_doc_fp(doc)) return false;

    if (doc->fmt == PP_FMT_FB2 && (zip_entry_idx & 0x8000U)) {
        uint8_t bi = (uint8_t)(zip_entry_idx & 0x7FFFU);
        if (bi >= doc->fb2_bin_count) return false;
        size_t xlen = 0;
        bool xheap = false;
        uint8_t *xml_buf = fb2_load_full_xml_buf(doc, &xlen, &xheap);
        if (!xml_buf) return false;
        const fb2_binary_t *bin = &doc->fb2_bins[bi];
        if ((uint64_t)bin->b64_off + (uint64_t)bin->b64_len > (uint64_t)xlen) {
            if (xheap) hal_psram_free(xml_buf);
            return false;
        }
        uint8_t *dec = (uint8_t *)hal_psram_alloc((bin->b64_len * 3U) / 4U + 16U);
        if (!dec) {
            if (xheap) hal_psram_free(xml_buf);
            return false;
        }
        size_t dlen = base64_decode_buf((const char *)xml_buf + bin->b64_off,
                                        bin->b64_len, dec, (bin->b64_len * 3U) / 4U + 8U);
        if (xheap) hal_psram_free(xml_buf);
        bool ok = (dlen > 16) && (cover_crop
                                      ? pp_image_decode_cover_4bpp(dec, dlen, target_w, target_h, binary_only, out_img)
                                      : pp_image_decode_to_4bpp(dec, dlen, target_w, target_h, binary_only, out_img));
        hal_psram_free(dec);
        doc->spine_ready = false; // 触发下一次排版时重填当前章缓冲
        return ok;
    }

    if ((doc->fmt != PP_FMT_EPUB && doc->fmt != PP_FMT_CBZ) || zip_entry_idx >= doc->zip_count) {
        return false;
    }
    const epub_zip_entry_t *ent = &doc->zip_entries[zip_entry_idx];
    if (ent->uncomp_size == 0 || ent->uncomp_size > 16U * 1024U * 1024U) return false;

    // 路径 1：无压缩 STORED 图片条目（EPUB/CBZ 中 JPEG/PNG 占绝大多数）直接按文件切片流式解码，0 额外整图缓冲！
    // Path 1: STORED (method=0) images stream directly from the ZIP file slice with zero full-file PSRAM buffer!
    if (ent->method == 0) {
        uint64_t data_off = 0ULL;
        if (!epub_zip_locate_data_offset(doc->fp, ent, &data_off)) return false;
        return pp_image_decode_file_slice_4bpp(doc->fp, data_off, (size_t)ent->uncomp_size,
                                               target_w, target_h, binary_only, cover_crop, out_img);
    }

    // 路径 2：<=384KB 的 DEFLATED 图片直接复用静态 epub_inflate_pool（零堆分配）。
    // Path 2: small DEFLATED images (<=384KB) reuse static epub_inflate_pool with zero heap alloc.
    if (ent->method == 8 && ent->uncomp_size <= s_arenas->epub_inflate_cap) {
        size_t len = 0;
        return epub_zip_extract_to(doc->fp, ent, s_arenas->epub_inflate_pool, ent->uncomp_size, &len) &&
               (cover_crop
                    ? pp_image_decode_cover_4bpp(s_arenas->epub_inflate_pool, len,
                                                 target_w, target_h, binary_only, out_img)
                    : pp_image_decode_to_4bpp(s_arenas->epub_inflate_pool, len,
                                              target_w, target_h, binary_only, out_img));
    }

    // 路径 3：>384KB 的大 DEFLATED 图片（如 Sigil/Calibre 压缩的 1.7MB+ 封面/插图）走 ~47KB 流式边解压边解码，
    // 彻底消除 8MB PSRAM 真机上整图缓冲 OOM 导致封面/插图空白的问题！
    // Path 3: >384KB DEFLATED images stream-inflate directly into the 4bpp decoder (~47KB ring, zero full-file buffer).
    if (ent->method == 8) {
        uint64_t data_off = 0ULL;
        if (!epub_zip_locate_data_offset(doc->fp, ent, &data_off)) return false;
        return pp_image_decode_deflate_slice_4bpp(doc->fp, data_off, (size_t)ent->comp_size,
                                                  (size_t)ent->uncomp_size,
                                                  target_w, target_h, binary_only, cover_crop, out_img);
    }
    return false;
}

bool pp_book_fetch_image(void *doc_ptr, uint16_t zip_entry_idx,
                         uint16_t target_w, uint16_t target_h,
                         bool binary_only, pp_decoded_image_t *out_img) {
    return book_fetch_image_impl((pp_book_doc_t *)doc_ptr, zip_entry_idx,
                                 target_w, target_h, binary_only, false, out_img);
}

bool pp_book_has_cover(const pp_book_doc_t *doc) {
    if (!doc) return false;
    if (doc->fmt == PP_FMT_EPUB || doc->fmt == PP_FMT_CBZ) {
        return doc->cover_zip_idx >= 0 && doc->cover_zip_idx < (int32_t)doc->zip_count;
    }
    if (doc->fmt == PP_FMT_FB2) {
        return doc->fb2_cover_bin_idx >= 0 && doc->fb2_cover_bin_idx < (int8_t)doc->fb2_bin_count;
    }
    return false;
}

bool pp_book_fetch_cover(pp_book_doc_t *doc, uint16_t target_w, uint16_t target_h,
                         pp_decoded_image_t *out_img) {
    if (!doc || !out_img || !pp_book_has_cover(doc)) return false;
    if (doc->fmt == PP_FMT_FB2) {
        return book_fetch_image_impl(doc, (uint16_t)(0x8000U | (uint8_t)doc->fb2_cover_bin_idx),
                                     target_w, target_h, false, true, out_img);
    }
    return book_fetch_image_impl(doc, (uint16_t)doc->cover_zip_idx,
                                 target_w, target_h, false, true, out_img);
}

bool pp_book_fetch_cover_from_path(const char *path, uint16_t target_w, uint16_t target_h,
                                   pp_decoded_image_t *out_img) {
    if (!path || !path[0] || !out_img || !s_arenas) return false;
    pp_book_format_t fmt = pp_book_detect_format(path);
    if (fmt != PP_FMT_EPUB && fmt != PP_FMT_CBZ && fmt != PP_FMT_FB2) return false;

    pp_config_t dummy_cfg;
    pp_config_set_defaults(&dummy_cfg);
    pp_book_doc_t *tmp = pp_book_open(path, &dummy_cfg, NULL);
    if (!tmp) return false;
    bool ok = pp_book_fetch_cover(tmp, target_w, target_h, out_img);
    pp_book_close(tmp);
    return ok;
}
