/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：.pdict 与 StarDict (.ifo/.idx[.gz]/.dict[.dz]) 二分查词器、子目录递归扫描、
 *       稀疏块索引（<=16KB PSRAM/词典）、dictzip O(1) 随机分块解压、免分词正向最大匹配与状态诊断。
 *
 * English: Binary-search lookup engine for .pdict and StarDict (.ifo/.idx[.gz]/.dict[.dz])
 * with recursive /sdcard/Dicts scanning, sparse block indexing (<=16KB PSRAM/dict),
 * O(1) dictzip chunk decompression, CJK forward max-match + containing fallback, and diagnostics.
 *
 * 冻结：优先查询用户放入 /sdcard/Dicts 的词典，未命中回退内置 starter_dict.pdict；
 *       严禁整本词典读入内存，索引与查词必须保持轻量低内存与零常驻 FATFS 句柄。
 * Frozen: Query user dictionaries in /sdcard/Dicts first, then fall back to built-in
 * starter_dict.pdict; never load full payloads into RAM and keep zero idle FATFS handles.
 */

#include "pp_dict.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "miniz.h"
#endif

#include "board_hal.h"
#include "pp_encoding.h"

extern int   stbi_zlib_decode_noheader_buffer(char *obuffer, int olen, const char *ibuffer, int ilen);
#ifndef ESP_PLATFORM
extern char *stbi_zlib_decode_noheader_malloc(char const *buffer, int len, int *outlen);
extern void  stbi_image_free(void *retval_from_stbi_load);
#endif

#define MAX_LOADED_DICTS      8
#define MAX_DICT_ENTRIES      2000000U
#define PDICT_RAM_IDX_LIMIT   4096U
#define SD_SPARSE_MAX_BLOCKS  4096U
#define DICT_SCAN_MAX_DEPTH   3

typedef enum {
    DICT_FMT_PDICT = 0,
    DICT_FMT_STARDICT,
} dict_fmt_t;

typedef struct {
    uint32_t payload_offset;
    uint16_t record_len;
    uint8_t  head_len;
    uint8_t  phon_len;
} pdict_idx_rec_t;

typedef struct {
    bool             active;
    bool             is_builtin;
    dict_fmt_t       fmt;
    char             name[48];
    char             path_main[PP_MAX_PATH + 16];  ///< .pdict 或 StarDict .dict/.dict.dz 路径
    char             path_idx[PP_MAX_PATH + 16];   ///< StarDict .idx 路径
    FILE            *fp_main;                      ///< 查词会话期临时打开的文件句柄
    FILE            *fp_idx;                       ///< 查词会话期临时打开的 .idx 句柄
    uint32_t         entry_count;
    uint64_t         main_file_size;               ///< 主数据文件字节大小（防偏移溢出越界） / Main file byte size
    // .pdict 字段
    uint32_t         payload_file_off;
    pdict_idx_rec_t *pdict_idx;                    ///< 小词典常驻 PSRAM 索引（<=4096 词）
    // StarDict 稀疏块索引与格式元数据
    uint32_t        *sd_blk_offsets;               ///< 每 sd_stride 条词头在 .idx 中的字节偏移
    uint32_t         sd_blk_count;
    uint32_t         sd_stride;
    uint32_t         sd_idx_file_size;
    bool             sd_offset_64bit;
    bool             sd_raw_strcmp;                ///< 若 .idx 按原始 strcmp 排序则为 true
    char             sd_sametype[16];              ///< .ifo 中的 sametypesequence
    // Dictzip (.dict.dz) 随机访问分块表与会话单块缓存
    bool             sd_is_dictzip;
    uint32_t         dz_data_off;                  ///< 第 0 块压缩数据在 .dict.dz 中的起始偏移
    uint16_t         dz_chlen;                     ///< 单块解压后字节数（常见 58315）
    uint16_t         dz_chcnt;                     ///< 分块总数
    uint16_t        *dz_chunks;                    ///< 每块压缩字节长度表
    uint8_t         *dz_cache_buf;                 ///< 会话期内最近解压块缓存（查完释放） / Per-session chunk cache
    uint32_t         dz_cache_idx;
    size_t           dz_cache_len;
    bool             dz_cache_valid;
} loaded_dict_t;

static loaded_dict_t    s_dicts[MAX_LOADED_DICTS];
static pp_dict_status_t s_status;
static int              s_session_depth = 0;

/* ---- 基础字节序、字符串与会话句柄管理 / Endian, String & Handle Helpers ---- */

static uint16_t rd_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int ascii_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int stardict_strcmp(const char *a, const char *b) {
    int c = ascii_strcasecmp(a, b);
    return (c != 0) ? c : strcmp(a, b);
}

static void record_issue(const char *msg) {
    s_status.skipped_count++;
    if (msg && msg[0] && !s_status.last_issue[0]) {
        snprintf(s_status.last_issue, sizeof(s_status.last_issue), "%s", msg);
    }
}

static void extract_stem_basename(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!path) return;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t n = dot && dot > base ? (size_t)(dot - base) : strlen(base);
    if (n >= cap) n = cap - 1U;
    memcpy(out, base, n);
    out[n] = '\0';
}

static void close_slot_handles(loaded_dict_t *d) {
    if (!d) return;
    if (d->fp_main) {
        fclose(d->fp_main);
        d->fp_main = NULL;
    }
    if (d->fp_idx) {
        fclose(d->fp_idx);
        d->fp_idx = NULL;
    }
    if (d->dz_cache_buf) {
        hal_psram_free(d->dz_cache_buf);
        d->dz_cache_buf   = NULL;
        d->dz_cache_len   = 0;
        d->dz_cache_valid = false;
    }
}

static void close_dict_slot(loaded_dict_t *d) {
    if (!d) return;
    close_slot_handles(d);
    if (d->pdict_idx)      hal_psram_free(d->pdict_idx);
    if (d->sd_blk_offsets) hal_psram_free(d->sd_blk_offsets);
    if (d->dz_chunks)      hal_psram_free(d->dz_chunks);
    memset(d, 0, sizeof(*d));
}

static bool ensure_slot_open(loaded_dict_t *d) {
    if (!d || !d->active) return false;
    if (!d->fp_main) {
        d->fp_main = fopen(d->path_main, "rb");
        if (!d->fp_main) return false;
    }
    if (d->fmt == DICT_FMT_STARDICT && !d->fp_idx) {
        d->fp_idx = fopen(d->path_idx, "rb");
        if (!d->fp_idx) {
            fclose(d->fp_main);
            d->fp_main = NULL;
            return false;
        }
    }
    return true;
}

static void dict_session_begin(void) {
    s_session_depth++;
}

static void dict_session_end(void) {
    if (s_session_depth > 0) s_session_depth--;
    if (s_session_depth == 0) {
        for (int i = 0; i < MAX_LOADED_DICTS; ++i) {
            close_slot_handles(&s_dicts[i]);
        }
    }
}

static void refresh_status_summary(void) {
    s_status.builtin_active   = s_dicts[MAX_LOADED_DICTS - 1].active;
    s_status.external_count   = 0;
    s_status.external_entries = 0;
    s_status.external_names[0] = '\0';

    size_t pos = 0;
    for (int i = 0; i < MAX_LOADED_DICTS - 1; ++i) {
        if (!s_dicts[i].active) continue;
        s_status.external_count++;
        s_status.external_entries += s_dicts[i].entry_count;
        const char *nm = s_dicts[i].name[0] ? s_dicts[i].name : "外置词典";
        if (pos > 0 && pos + 4 < sizeof(s_status.external_names)) {
            int w = snprintf(s_status.external_names + pos, sizeof(s_status.external_names) - pos, "、");
            if (w > 0) pos += (size_t)w;
        }
        if (pos + 2 < sizeof(s_status.external_names)) {
            int w = snprintf(s_status.external_names + pos, sizeof(s_status.external_names) - pos, "%s", nm);
            if (w > 0) {
                pos += (size_t)w;
                if (pos >= sizeof(s_status.external_names)) pos = sizeof(s_status.external_names) - 1U;
            }
        }
    }
}

/* ---- 原始 DEFLATE / Gzip / Dictzip 解压支持 / Raw DEFLATE, Gzip & Dictzip ---- */

static bool dict_raw_inflate(const uint8_t *comp, size_t comp_len,
                             uint8_t *dst, size_t dst_cap, size_t *out_actual) {
    if (!comp || !dst || dst_cap == 0) return false;
#ifdef ESP_PLATFORM
    tinfl_decompressor *decomp = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
    if (decomp) {
        tinfl_init(decomp);
        size_t in_bytes = comp_len, out_bytes = dst_cap;
        tinfl_status st = tinfl_decompress(decomp, comp, &in_bytes, dst, dst, &out_bytes,
                                           TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        hal_psram_free(decomp);
        if (st == TINFL_STATUS_DONE && out_bytes > 0) {
            if (out_actual) *out_actual = out_bytes;
            return true;
        }
    }
    int got_fb = stbi_zlib_decode_noheader_buffer((char *)dst, (int)dst_cap,
                                                  (const char *)comp, (int)comp_len);
    if (got_fb > 0) {
        if (out_actual) *out_actual = (size_t)got_fb;
        return true;
    }
    return false;
#else
    int got = stbi_zlib_decode_noheader_buffer((char *)dst, (int)dst_cap,
                                               (const char *)comp, (int)comp_len);
    if (got > 0) {
        if (out_actual) *out_actual = (size_t)got;
        return true;
    }
    return false;
#endif
}

// 解析 RFC 1952 gzip 头部及可选 dictzip FEXTRA 'RA' 随机分块索引表。
// Parse RFC 1952 gzip header and optional dictzip FEXTRA 'RA' random-access chunk table.
static bool parse_gzip_header(FILE *fp, uint32_t *out_data_off,
                              bool *out_is_dz, uint16_t *out_chlen,
                              uint16_t *out_chcnt, uint16_t **out_chunks) {
    if (out_is_dz)  *out_is_dz  = false;
    if (out_chlen)  *out_chlen  = 0;
    if (out_chcnt)  *out_chcnt  = 0;
    if (out_chunks) *out_chunks = NULL;

    if (!fp || fseek(fp, 0, SEEK_SET) != 0) return false;
    uint8_t hdr[10];
    if (fread(hdr, 1, 10, fp) != 10) return false;
    if (hdr[0] != 0x1FU || hdr[1] != 0x8BU || hdr[2] != 0x08U) return false;
    uint8_t flg = hdr[3];

    if (flg & 0x04U) { // FEXTRA
        uint8_t xl_raw[2];
        if (fread(xl_raw, 1, 2, fp) != 2) return false;
        uint16_t xlen = rd_le16(xl_raw);
        if (xlen > 0) {
            uint8_t *extra = (uint8_t *)hal_psram_alloc(xlen);
            if (!extra) return false;
            if (fread(extra, 1, xlen, fp) != xlen) {
                hal_psram_free(extra);
                return false;
            }
            size_t pos = 0;
            while (pos + 4U <= (size_t)xlen) {
                uint8_t  si1  = extra[pos];
                uint8_t  si2  = extra[pos + 1U];
                uint16_t slen = rd_le16(extra + pos + 2U);
                pos += 4U;
                if (pos + slen > (size_t)xlen) break;
                if (si1 == 'R' && si2 == 'A' && slen >= 6U && out_chunks) {
                    uint16_t ver   = rd_le16(extra + pos);
                    uint16_t chlen = rd_le16(extra + pos + 2U);
                    uint16_t chcnt = rd_le16(extra + pos + 4U);
                    if (ver == 1U && chlen > 0U && chcnt > 0U &&
                        (size_t)slen >= 6U + (size_t)chcnt * 2U) {
                        uint16_t *tbl = (uint16_t *)hal_psram_alloc((size_t)chcnt * sizeof(uint16_t));
                        if (tbl) {
                            for (uint16_t i = 0; i < chcnt; ++i) {
                                tbl[i] = rd_le16(extra + pos + 6U + (size_t)i * 2U);
                            }
                            if (*out_chunks) {
                                // 释放先前重复 'RA' 子字段已分配的分块表，防内存泄漏。
                                // Free any prior chunk table before overwriting on duplicate 'RA' subfields.
                                hal_psram_free(*out_chunks);
                                *out_chunks = NULL;
                            }
                            if (out_is_dz) *out_is_dz = true;
                            if (out_chlen) *out_chlen = chlen;
                            if (out_chcnt) *out_chcnt = chcnt;
                            *out_chunks = tbl;
                        }
                    }
                }
                pos += slen;
            }
            hal_psram_free(extra);
        }
    }

    if (flg & 0x08U) { // FNAME
        int c;
        size_t guard = 0;
        while ((c = fgetc(fp)) != EOF && c != 0 && guard++ < 4096U) {}
        if (c != 0) goto fail;
    }
    if (flg & 0x10U) { // FCOMMENT
        int c;
        size_t guard = 0;
        while ((c = fgetc(fp)) != EOF && c != 0 && guard++ < 8192U) {}
        if (c != 0) goto fail;
    }
    if (flg & 0x02U) { // FHCRC
        uint8_t crc2[2];
        if (fread(crc2, 1, 2, fp) != 2) goto fail;
    }

    long off = ftell(fp);
    if (off < 10L) goto fail;
    if (out_data_off) *out_data_off = (uint32_t)off;
    return true;

fail:
    if (out_chunks && *out_chunks) {
        hal_psram_free(*out_chunks);
        *out_chunks = NULL;
    }
    if (out_is_dz) *out_is_dz = false;
    return false;
}

// 一次性将 StarDict .idx.gz 流式解压到同目录 .idx（后续开机直读，避免重复解压）。
// Stream-decompress StarDict .idx.gz once into sibling .idx for fast subsequent opens.
static bool decompress_idx_gz_to_file(const char *gz_path, const char *idx_path) {
    FILE *f_in = fopen(gz_path, "rb");
    if (!f_in) return false;

    uint32_t data_off = 0;
    if (!parse_gzip_header(f_in, &data_off, NULL, NULL, NULL, NULL)) {
        fclose(f_in);
        return false;
    }
    if (fseek(f_in, 0, SEEK_END) != 0) {
        fclose(f_in);
        return false;
    }
    long fsz = ftell(f_in);
    const uint64_t k_max_gz_in  = 32ULL * 1024ULL * 1024ULL;
    const uint64_t k_max_gz_out = 64ULL * 1024ULL * 1024ULL;
    if (fsz <= 0 || (uint64_t)fsz <= (uint64_t)data_off + 8ULL) {
        fclose(f_in);
        return false;
    }
    uint64_t comp_total64 = (uint64_t)fsz - (uint64_t)data_off - 8ULL;
    if (comp_total64 == 0ULL || comp_total64 > k_max_gz_in) {
        fclose(f_in);
        return false;
    }
    uint32_t comp_total = (uint32_t)comp_total64;
    if (fseek(f_in, (long)data_off, SEEK_SET) != 0) {
        fclose(f_in);
        return false;
    }

    char part_path[PP_MAX_PATH + 24];
    snprintf(part_path, sizeof(part_path), "%s.part", idx_path);
    FILE *f_out = fopen(part_path, "wb");
    if (!f_out) {
        fclose(f_in);
        return false;
    }

    bool ok = false;
#ifdef ESP_PLATFORM
    tinfl_decompressor *decomp = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
    const size_t in_cap = 8192U;
    uint8_t *in_buf   = (uint8_t *)hal_psram_alloc(in_cap);
    uint8_t *out_ring = (uint8_t *)hal_psram_alloc(TINFL_LZ_DICT_SIZE);
    if (decomp && in_buf && out_ring) {
        tinfl_init(decomp);
        size_t in_avail = 0, in_pos = 0, out_pos = 0;
        uint32_t rem = comp_total;
        uint64_t total_out = 0ULL;
        for (;;) {
            if (in_pos >= in_avail && rem > 0) {
                size_t to_rd = rem > in_cap ? in_cap : rem;
                in_avail = fread(in_buf, 1, to_rd, f_in);
                in_pos = 0;
                if (in_avail == 0) {
                    ok = false;
                    break;
                }
                rem -= (uint32_t)in_avail;
            }
            size_t in_bytes  = in_avail - in_pos;
            size_t out_bytes = TINFL_LZ_DICT_SIZE - out_pos;
            mz_uint32 flags  = (rem > 0) ? TINFL_FLAG_HAS_MORE_INPUT : 0U;
            tinfl_status st = tinfl_decompress(decomp, in_buf + in_pos, &in_bytes,
                                               out_ring, out_ring + out_pos, &out_bytes, flags);
            in_pos += in_bytes;
            if (out_bytes > 0) {
                // 拦截 gzip 炸弹：超过 64 MB 立即中止并删除 .part，防止写满 SD 卡或启动 WDT 死循环。
                // Block gzip bombs (>64 MB) to prevent SD exhaustion and boot-loop WDT resets.
                if (total_out + (uint64_t)out_bytes > k_max_gz_out) {
                    ok = false;
                    break;
                }
                if (fwrite(out_ring + out_pos, 1, out_bytes, f_out) != out_bytes) {
                    ok = false;
                    break;
                }
                total_out += (uint64_t)out_bytes;
                out_pos = (out_pos + out_bytes) & (TINFL_LZ_DICT_SIZE - 1U);
            }
            if (st == TINFL_STATUS_DONE) {
                ok = true;
                break;
            }
            if (st < 0 || (st == TINFL_STATUS_NEEDS_MORE_INPUT && rem == 0 && in_pos >= in_avail)) {
                ok = false;
                break;
            }
        }
    }
    if (out_ring) hal_psram_free(out_ring);
    if (in_buf)   hal_psram_free(in_buf);
    if (decomp)   hal_psram_free(decomp);
#else
    // 宿主路径先读 gzip 尾部 ISIZE 预检并限时解压，避免恶意压缩包 OOM。
    // Pre-check gzip ISIZE trailer and enforce 64 MB cap on host path too.
    uint8_t trl[8] = { 0 };
    uint32_t isize_hint = 0;
    if (fseek(f_in, fsz - 8L, SEEK_SET) == 0 && fread(trl, 1, 8, f_in) == 8) {
        isize_hint = rd_le32(trl + 4);
    }
    if (isize_hint <= k_max_gz_out && fseek(f_in, (long)data_off, SEEK_SET) == 0) {
        uint8_t *comp = (uint8_t *)hal_psram_alloc(comp_total);
        if (comp && fread(comp, 1, comp_total, f_in) == comp_total) {
            size_t cap_out = isize_hint > 0U ? (size_t)isize_hint : (size_t)k_max_gz_out;
            if (cap_out > (size_t)k_max_gz_out) cap_out = (size_t)k_max_gz_out;
            uint8_t *dec = (uint8_t *)hal_psram_alloc(cap_out);
            if (dec) {
                int out_len = stbi_zlib_decode_noheader_buffer((char *)dec, (int)cap_out,
                                                               (const char *)comp, (int)comp_total);
                if (out_len > 0 && (uint64_t)out_len <= k_max_gz_out) {
                    ok = (fwrite(dec, 1, (size_t)out_len, f_out) == (size_t)out_len);
                }
                hal_psram_free(dec);
            }
        }
        if (comp) hal_psram_free(comp);
    }
#endif

    fclose(f_in);
    if (ferror(f_out) || fflush(f_out) != 0) ok = false;
    if (fclose(f_out) != 0) ok = false;
    if (!ok) {
        remove(part_path);
        return false;
    }
    remove(idx_path);
    if (rename(part_path, idx_path) != 0) {
        return false;
    }
    return true;
}

// 从 dictzip (.dict.dz) 按任意逻辑偏移 O(1) 随机读取并解压所需分块。
// Read an arbitrary uncompressed slice from a dictzip (.dict.dz) file in O(1) chunks.
static bool read_dictzip_slice(loaded_dict_t *d, uint32_t data_off, uint8_t *dst,
                               size_t want_len, size_t *out_got) {
    if (!d || !d->fp_main || !d->dz_chunks || d->dz_chlen == 0 || !dst || want_len == 0) return false;
    uint32_t c_idx = data_off / d->dz_chlen;
    uint32_t c_off = data_off % d->dz_chlen;
    if (c_idx >= d->dz_chcnt) return false;

    uint64_t file_off = (uint64_t)d->dz_data_off;
    for (uint32_t i = 0; i < c_idx; ++i) {
        file_off += (uint64_t)d->dz_chunks[i];
    }

    if (!d->dz_cache_buf) {
        d->dz_cache_buf = (uint8_t *)hal_psram_alloc((size_t)d->dz_chlen + 64U);
        if (!d->dz_cache_buf) return false;
    }

    size_t copied = 0;
    while (copied < want_len && c_idx < d->dz_chcnt) {
        uint16_t clen = d->dz_chunks[c_idx];
        if (clen == 0) break;
        size_t got_chunk = 0;
        if (d->dz_cache_valid && d->dz_cache_idx == c_idx) {
            got_chunk = d->dz_cache_len;
        } else {
            if (file_off > (uint64_t)LONG_MAX ||
                (d->main_file_size > 0ULL && (file_off > d->main_file_size ||
                                              (uint64_t)clen > d->main_file_size - file_off))) {
                break;
            }
            // 附加 5 字节空 BFINAL=1 stored 块，使 dictzip Z_FULL_FLUSH 分块可直接作为标准原始 DEFLATE 流解压。
            // Append a 5-byte empty BFINAL=1 stored block so Z_FULL_FLUSH dictzip chunks inflate cleanly.
            uint8_t *comp = (uint8_t *)hal_psram_alloc((size_t)clen + 5U);
            if (!comp) break;
            bool rd_ok = (fseek(d->fp_main, (long)file_off, SEEK_SET) == 0 &&
                          fread(comp, 1, clen, d->fp_main) == clen);
            if (!rd_ok) {
                hal_psram_free(comp);
                break;
            }
            comp[clen + 0U] = 0x01U;
            comp[clen + 1U] = 0x00U;
            comp[clen + 2U] = 0x00U;
            comp[clen + 3U] = 0xFFU;
            comp[clen + 4U] = 0xFFU;

            bool inf_ok = dict_raw_inflate(comp, (size_t)clen + 5U, d->dz_cache_buf,
                                           (size_t)d->dz_chlen + 32U, &got_chunk);
            hal_psram_free(comp);
            if (!inf_ok) {
                d->dz_cache_valid = false;
                break;
            }
            d->dz_cache_idx   = c_idx;
            d->dz_cache_len   = got_chunk;
            d->dz_cache_valid = true;
        }
        if (c_off >= got_chunk) break;

        size_t avail = got_chunk - c_off;
        size_t take  = (want_len - copied < avail) ? (want_len - copied) : avail;
        memcpy(dst + copied, d->dz_cache_buf + c_off, take);
        copied   += take;
        file_off += (uint64_t)clen;
        c_idx++;
        c_off = 0;
    }

    if (out_got) *out_got = copied;
    return copied > 0;
}

/* ---- 词典文件挂载 (.pdict & StarDict) / Dictionary Openers ---- */

static bool find_companion_file(const char *dir_path, const char *stem_name,
                                const char *suffix, char *out_path, size_t cap) {
    char expected[PP_MAX_PATH];
    int en = snprintf(expected, sizeof(expected), "%s%s", stem_name, suffix);
    if (en <= 0 || (size_t)en >= sizeof(expected)) return false;
    int pn = snprintf(out_path, cap, "%s/%s", dir_path, expected);
    if (pn <= 0 || (size_t)pn >= cap) return false;

    struct stat st;
    if (stat(out_path, &st) == 0 && S_ISREG(st.st_mode)) {
        return true;
    }

    DIR *d = opendir(dir_path);
    if (!d) return false;
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strcasecmp(ent->d_name, expected) == 0) {
            int dn = snprintf(out_path, cap, "%s/%s", dir_path, ent->d_name);
            if (dn > 0 && (size_t)dn < cap && stat(out_path, &st) == 0 && S_ISREG(st.st_mode)) {
                found = true;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static bool open_pdict_file(loaded_dict_t *slot, const char *path, bool is_builtin) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    uint8_t hdr[16];
    if (fread(hdr, 1, 16, f) != 16 || memcmp(hdr, "PDCT", 4) != 0 || rd_le16(hdr + 4) != 1) {
        fclose(f);
        if (!is_builtin) record_issue(".pdict 文件头无效或版本不兼容");
        return false;
    }
    uint32_t count = rd_le32(hdr + 8);
    if (count == 0 || count > MAX_DICT_ENTRIES) {
        fclose(f);
        if (!is_builtin) record_issue(".pdict 词条数量无效或超出上限");
        return false;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long fsz = ftell(f);
    uint64_t payload_off64 = 16ULL + (uint64_t)count * 8ULL;
    if (fsz <= 0 || (uint64_t)fsz < payload_off64 || payload_off64 > (uint64_t)UINT32_MAX ||
        fseek(f, 16L, SEEK_SET) != 0) {
        fclose(f);
        if (!is_builtin) record_issue(".pdict 索引表不完整");
        return false;
    }

    close_dict_slot(slot);
    slot->active           = true;
    slot->is_builtin       = is_builtin;
    slot->fmt              = DICT_FMT_PDICT;
    slot->entry_count      = count;
    slot->main_file_size   = (uint64_t)fsz;
    slot->payload_file_off = (uint32_t)payload_off64;
    snprintf(slot->path_main, sizeof(slot->path_main), "%s", path);
    if (is_builtin) {
        snprintf(slot->name, sizeof(slot->name), "内置词典");
    } else {
        extract_stem_basename(path, slot->name, sizeof(slot->name));
    }

    // 仅小词典（<=4096 词，<=32KB）常驻 PSRAM 索引表；大词典直接二分 fseek，零 PSRAM 占用。
    // Cache index in PSRAM only for small <=4096-entry dicts; larger dicts binary-search directly on disk.
    if (is_builtin || count <= PDICT_RAM_IDX_LIMIT) {
        slot->pdict_idx = (pdict_idx_rec_t *)hal_psram_alloc(count * sizeof(pdict_idx_rec_t));
        if (slot->pdict_idx) {
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t raw[8];
                if (fread(raw, 1, 8, f) != 8) {
                    hal_psram_free(slot->pdict_idx);
                    slot->pdict_idx = NULL;
                    slot->active    = false;
                    fclose(f);
                    if (!is_builtin) record_issue(".pdict 索引表不完整");
                    return false;
                }
                slot->pdict_idx[i].payload_offset = rd_le32(raw);
                slot->pdict_idx[i].record_len     = rd_le16(raw + 4);
                slot->pdict_idx[i].head_len       = raw[6];
                slot->pdict_idx[i].phon_len       = raw[7];
            }
        }
    }
    fclose(f);
    return true;
}

static bool parse_stardict_ifo(const char *ifo_path, uint32_t *out_wc, bool *out_bits64,
                               char *out_name, size_t name_cap,
                               char *out_sametype, size_t st_cap) {
    *out_wc     = 0;
    *out_bits64 = false;
    if (out_name && name_cap)     out_name[0] = '\0';
    if (out_sametype && st_cap)   out_sametype[0] = '\0';

    FILE *f = fopen(ifo_path, "rb");
    if (!f) return false;

    char line[512];
    bool first_line = true;
    while (fgets(line, sizeof(line), f) != NULL) {
        char *p = line;
        if (first_line) {
            first_line = false;
            if ((unsigned char)p[0] == 0xEFU && (unsigned char)p[1] == 0xBBU && (unsigned char)p[2] == 0xBFU) {
                p += 3;
            }
        }
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
            p[--len] = '\0';
        }
        if (strncmp(p, "wordcount=", 10) == 0) {
            *out_wc = (uint32_t)strtoul(p + 10, NULL, 10);
        } else if (strncmp(p, "idxoffsetbits=", 14) == 0) {
            *out_bits64 = (strtoul(p + 14, NULL, 10) == 64UL);
        } else if (strncmp(p, "bookname=", 9) == 0 && out_name && name_cap > 1U) {
            snprintf(out_name, name_cap, "%s", p + 9);
        } else if (strncmp(p, "sametypesequence=", 17) == 0 && out_sametype && st_cap > 1U) {
            snprintf(out_sametype, st_cap, "%s", p + 17);
        }
    }
    fclose(f);
    return true;
}

static bool open_stardict_triplet(loaded_dict_t *slot, const char *ifo_path) {
    const char *slash = strrchr(ifo_path, '/');
    char dir_path[PP_MAX_PATH];
    char stem_name[PP_MAX_PATH];
    if (slash) {
        size_t dlen = (size_t)(slash - ifo_path);
        if (dlen >= sizeof(dir_path)) return false;
        memcpy(dir_path, ifo_path, dlen);
        dir_path[dlen] = '\0';
        snprintf(stem_name, sizeof(stem_name), "%s", slash + 1);
    } else {
        snprintf(dir_path, sizeof(dir_path), ".");
        snprintf(stem_name, sizeof(stem_name), "%s", ifo_path);
    }
    char *dot = strrchr(stem_name, '.');
    if (!dot || strcasecmp(dot, ".ifo") != 0) return false;
    *dot = '\0';

    uint32_t wordcount_hint = 0;
    bool     bits64         = false;
    char     bookname[48]   = { 0 };
    char     sametype[16]   = { 0 };
    if (!parse_stardict_ifo(ifo_path, &wordcount_hint, &bits64,
                            bookname, sizeof(bookname), sametype, sizeof(sametype))) {
        record_issue("无法读取 StarDict .ifo 配置文件");
        return false;
    }

    // 查找配套 .idx（若仅存在 .idx.gz 则自动一次性解压生成同目录 .idx）
    // Locate companion .idx (or auto-unpack .idx.gz once into sibling .idx).
    char idx_path[PP_MAX_PATH + 16];
    if (!find_companion_file(dir_path, stem_name, ".idx", idx_path, sizeof(idx_path))) {
        char idxgz_path[PP_MAX_PATH + 16];
        if (find_companion_file(dir_path, stem_name, ".idx.gz", idxgz_path, sizeof(idxgz_path))) {
            int in = snprintf(idx_path, sizeof(idx_path), "%s/%s.idx", dir_path, stem_name);
            if (in <= 0 || (size_t)in >= sizeof(idx_path) || !decompress_idx_gz_to_file(idxgz_path, idx_path)) {
                record_issue("StarDict .idx.gz 解压失败，请在电脑端解压为 .idx");
                return false;
            }
        } else {
            record_issue("StarDict 缺少配套 .idx 索引文件");
            return false;
        }
    }

    // 查找配套 .dict 或 .dict.dz (dictzip)
    // Locate companion .dict or dictzip-compressed .dict.dz.
    char dict_path[PP_MAX_PATH + 16];
    bool is_dz = false;
    if (!find_companion_file(dir_path, stem_name, ".dict", dict_path, sizeof(dict_path))) {
        if (find_companion_file(dir_path, stem_name, ".dict.dz", dict_path, sizeof(dict_path))) {
            is_dz = true;
        } else {
            record_issue("StarDict 缺少配套 .dict 或 .dict.dz 数据文件");
            return false;
        }
    }

    struct stat st_dict;
    if (stat(dict_path, &st_dict) != 0 || st_dict.st_size <= 0) {
        record_issue("无法获取 StarDict 数据文件大小");
        return false;
    }
    uint64_t dict_fsz = (uint64_t)st_dict.st_size;

    uint32_t  dz_data_off = 0;
    uint16_t  dz_chlen    = 0;
    uint16_t  dz_chcnt    = 0;
    uint16_t *dz_chunks   = NULL;
    if (is_dz) {
        FILE *f_dz = fopen(dict_path, "rb");
        if (!f_dz) {
            record_issue("无法打开 StarDict .dict.dz 文件");
            return false;
        }
        bool dz_ok = parse_gzip_header(f_dz, &dz_data_off, &is_dz, &dz_chlen, &dz_chcnt, &dz_chunks);
        fclose(f_dz);
        if (!dz_ok || !is_dz || !dz_chunks || dz_chcnt == 0) {
            if (dz_chunks) hal_psram_free(dz_chunks);
            record_issue(".dict.dz 缺少 dictzip 随机索引，请解压为 .dict");
            return false;
        }
    }

    FILE *f_idx = fopen(idx_path, "rb");
    if (!f_idx) {
        if (dz_chunks) hal_psram_free(dz_chunks);
        record_issue("无法打开 StarDict .idx 文件");
        return false;
    }
    if (fseek(f_idx, 0, SEEK_END) != 0) {
        fclose(f_idx);
        if (dz_chunks) hal_psram_free(dz_chunks);
        return false;
    }
    long idx_fsz_l = ftell(f_idx);
    if (idx_fsz_l <= 8L || fseek(f_idx, 0, SEEK_SET) != 0) {
        fclose(f_idx);
        if (dz_chunks) hal_psram_free(dz_chunks);
        record_issue("StarDict .idx 文件为空或损坏");
        return false;
    }
    uint32_t idx_fsz = (uint32_t)idx_fsz_l;

    // 稀疏块索引：最多 4096 个锚点（<=16KB PSRAM），百万级大词典也绝不 OOM。
    // Sparse block index: at most 4096 anchors (<=16KB PSRAM), supporting multi-million entry dicts safely.
    uint32_t est_words = wordcount_hint > 0U ? wordcount_hint : (idx_fsz / 12U + 1U);
    if (est_words > MAX_DICT_ENTRIES) est_words = MAX_DICT_ENTRIES;
    uint32_t stride = (est_words + SD_SPARSE_MAX_BLOCKS - 1U) / SD_SPARSE_MAX_BLOCKS;
    if (stride < 1U) stride = 1U;

    uint32_t *offs = (uint32_t *)hal_psram_alloc(SD_SPARSE_MAX_BLOCKS * sizeof(uint32_t));
    const size_t io_cap = 16384U;
    uint8_t *io_buf = (uint8_t *)hal_psram_alloc(io_cap);
    if (!offs || !io_buf) {
        if (offs)      hal_psram_free(offs);
        if (io_buf)    hal_psram_free(io_buf);
        if (dz_chunks) hal_psram_free(dz_chunks);
        fclose(f_idx);
        record_issue("PSRAM 不足，无法构建词典稀疏索引");
        return false;
    }

    uint32_t actual      = 0;
    uint32_t blk_cnt     = 0;
    uint32_t cur_pos     = 0;
    uint32_t meta_bytes  = bits64 ? 12U : 8U;
    size_t   buf_pos     = 0, buf_len = 0;
    int      skip_rem    = 0;
    bool     in_word     = true;
    bool     cap_head    = false;
    char     cur_head[64];
    char     prev_head[64] = { 0 };
    size_t   cur_hlen    = 0;
    uint32_t sd_inv      = 0;
    uint32_t raw_inv     = 0;
    bool     have_prev   = false;

    while (actual < MAX_DICT_ENTRIES) {
        if (buf_pos >= buf_len) {
            buf_len = fread(io_buf, 1, io_cap, f_idx);
            buf_pos = 0;
            if (buf_len == 0) break;
        }
        uint8_t b = io_buf[buf_pos++];
        if (skip_rem > 0) {
            cur_pos++;
            skip_rem--;
            if (skip_rem == 0) {
                actual++;
                in_word = true;
            }
            continue;
        }
        if (in_word) {
            in_word  = false;
            cap_head = false;
            cur_hlen = 0;
            if ((actual % stride) == 0U) {
                if (blk_cnt >= SD_SPARSE_MAX_BLOCKS) {
                    uint32_t half = blk_cnt / 2U;
                    for (uint32_t i = 0; i < half; ++i) offs[i] = offs[i * 2U];
                    blk_cnt = half;
                    stride *= 2U;
                }
                if ((actual % stride) == 0U) {
                    offs[blk_cnt++] = cur_pos;
                    cap_head = true;
                }
            }
        }
        cur_pos++;
        if (b == 0) {
            if (cap_head) {
                cur_head[cur_hlen] = '\0';
                if (have_prev) {
                    if (stardict_strcmp(prev_head, cur_head) > 0) sd_inv++;
                    if (strcmp(prev_head, cur_head) > 0)          raw_inv++;
                }
                memcpy(prev_head, cur_head, cur_hlen + 1U);
                have_prev = true;
            }
            skip_rem = (int)meta_bytes;
        } else if (cap_head && cur_hlen + 1U < sizeof(cur_head)) {
            cur_head[cur_hlen++] = (char)b;
        }
    }

    hal_psram_free(io_buf);
    fclose(f_idx);

    if (actual == 0 || blk_cnt == 0) {
        hal_psram_free(offs);
        if (dz_chunks) hal_psram_free(dz_chunks);
        record_issue("StarDict .idx 未解析到有效词条");
        return false;
    }

    // 小词典紧缩偏移数组，释放多余 PSRAM。
    // Shrink offset table when sparse block count is small.
    if (blk_cnt < SD_SPARSE_MAX_BLOCKS / 2U) {
        uint32_t *tight = (uint32_t *)hal_psram_alloc(blk_cnt * sizeof(uint32_t));
        if (tight) {
            memcpy(tight, offs, blk_cnt * sizeof(uint32_t));
            hal_psram_free(offs);
            offs = tight;
        }
    }

    close_dict_slot(slot);
    slot->active           = true;
    slot->is_builtin       = false;
    slot->fmt              = DICT_FMT_STARDICT;
    slot->entry_count      = actual;
    slot->main_file_size   = dict_fsz;
    slot->sd_blk_offsets   = offs;
    slot->sd_blk_count     = blk_cnt;
    slot->sd_stride        = stride;
    slot->sd_idx_file_size = idx_fsz;
    slot->sd_offset_64bit  = bits64;
    slot->sd_raw_strcmp    = (raw_inv < sd_inv);
    slot->sd_is_dictzip    = is_dz;
    slot->dz_data_off      = dz_data_off;
    slot->dz_chlen         = dz_chlen;
    slot->dz_chcnt         = dz_chcnt;
    slot->dz_chunks        = dz_chunks;
    snprintf(slot->path_main, sizeof(slot->path_main), "%s", dict_path);
    snprintf(slot->path_idx,  sizeof(slot->path_idx),  "%s", idx_path);
    snprintf(slot->sd_sametype, sizeof(slot->sd_sametype), "%s", sametype);
    snprintf(slot->name, sizeof(slot->name), "%s", bookname[0] ? bookname : stem_name);
    return true;
}

/* ---- StarDict 释义解析与标记清洗 / StarDict Record Decoding & Markup Cleanup ---- */

static void append_clean_text(char *dst, size_t cap, const char *src, size_t slen, bool strip_markup) {
    if (!dst || cap < 2U || !src || slen == 0) return;
    size_t dpos = strlen(dst);
    if (dpos > 0 && dpos + 2U < cap && dst[dpos - 1] != '\n' && dst[dpos - 1] != ' ') {
        dst[dpos++] = '\n';
        dst[dpos]   = '\0';
    }

    bool in_tag = false;
    char tag_buf[16];
    size_t tag_len = 0;

    for (size_t i = 0; i < slen && dpos + 1U < cap; ++i) {
        char c = src[i];
        if (strip_markup) {
            if (c == '<') {
                in_tag  = true;
                tag_len = 0;
                continue;
            }
            if (in_tag) {
                if (c == '>') {
                    in_tag = false;
                    tag_buf[tag_len] = '\0';
                    if (strcasecmp(tag_buf, "br") == 0 || strcasecmp(tag_buf, "br/") == 0 ||
                        strcasecmp(tag_buf, "/p") == 0 || strcasecmp(tag_buf, "/div") == 0 ||
                        strcasecmp(tag_buf, "/li") == 0 || strcasecmp(tag_buf, "/dtrn") == 0 ||
                        strcasecmp(tag_buf, "/tr") == 0) {
                        if (dpos > 0 && dst[dpos - 1] != '\n') dst[dpos++] = '\n';
                    }
                } else if (tag_len + 1U < sizeof(tag_buf) && c != ' ' && c != '\t') {
                    tag_buf[tag_len++] = c;
                }
                continue;
            }
            if (c == '&') {
                if (i + 3U < slen && strncmp(src + i, "&lt;", 4) == 0)        { c = '<'; i += 3U; }
                else if (i + 3U < slen && strncmp(src + i, "&gt;", 4) == 0)   { c = '>'; i += 3U; }
                else if (i + 4U < slen && strncmp(src + i, "&amp;", 5) == 0)  { c = '&'; i += 4U; }
                else if (i + 5U < slen && strncmp(src + i, "&quot;", 6) == 0) { c = '"'; i += 5U; }
                else if (i + 5U < slen && strncmp(src + i, "&apos;", 6) == 0) { c = '\''; i += 5U; }
                else if (i + 5U < slen && strncmp(src + i, "&nbsp;", 6) == 0) { c = ' '; i += 5U; }
            }
        }
        if (c == '\r') continue;
        if (c == '\n') {
            if (dpos == 0 || dst[dpos - 1] == '\n') continue;
            dst[dpos++] = '\n';
        } else if (c == '\t') {
            if (dpos > 0 && dst[dpos - 1] != ' ' && dst[dpos - 1] != '\n') dst[dpos++] = ' ';
        } else {
            dst[dpos++] = c;
        }
    }
    // 截断时修剪末尾残缺多字节 UTF-8 序列，避免词典长释义末尾出现乱码方块。
    // Trim any incomplete trailing UTF-8 sequence when truncated so long definitions stay valid UTF-8.
    if (dpos > 0U) {
        size_t back = dpos;
        while (back > 0U && ((uint8_t)dst[back - 1U] & 0xC0U) == 0x80U) back--;
        if (back > 0U) {
            uint8_t lead = (uint8_t)dst[back - 1U];
            size_t need = 1U;
            if ((lead & 0xE0U) == 0xC0U)      need = 2U;
            else if ((lead & 0xF0U) == 0xE0U) need = 3U;
            else if ((lead & 0xF8U) == 0xF0U) need = 4U;
            if (dpos - (back - 1U) < need) {
                dpos = back - 1U;
            }
        }
    }
    while (dpos > 0 && (dst[dpos - 1] == ' ' || dst[dpos - 1] == '\n')) dpos--;
    dst[dpos] = '\0';
}

static bool decode_stardict_record(loaded_dict_t *d, const char *head,
                                   uint32_t data_off, uint32_t data_sz,
                                   pp_dict_match_t *out) {
    if (!d || !head || !out || data_sz == 0) return false;
    size_t want = data_sz > 4095U ? 4095U : (size_t)data_sz;
    uint8_t *raw = (uint8_t *)hal_psram_alloc(want + 1U);
    if (!raw) return false;

    size_t got = 0;
    bool rd_ok = false;
    if (d->sd_is_dictzip) {
        rd_ok = read_dictzip_slice(d, data_off, raw, want, &got);
    } else if (fseek(d->fp_main, (long)data_off, SEEK_SET) == 0) {
        got   = fread(raw, 1, want, d->fp_main);
        rd_ok = (got > 0);
    }
    if (!rd_ok || got == 0) {
        hal_psram_free(raw);
        return false;
    }
    raw[got] = '\0';

    memset(out, 0, sizeof(*out));
    snprintf(out->headword,  sizeof(out->headword),  "%s", head);
    snprintf(out->dict_name, sizeof(out->dict_name), "%s", d->name);

    if (d->sd_sametype[0]) {
        size_t pos = 0;
        for (size_t ti = 0; d->sd_sametype[ti] && pos < got; ++ti) {
            char t = d->sd_sametype[ti];
            bool is_last = (d->sd_sametype[ti + 1] == '\0');
            if (t >= 'A' && t <= 'Z') {
                if (is_last) break;
                if (pos + 4U > got) break;
                uint32_t bsz = rd_be32(raw + pos);
                // 防止 32 位 pos + 4 + bsz 回绕导致死循环。
                // Prevent 32-bit wraparound infinite loop on malformed bsz values.
                if ((size_t)bsz > got - pos - 4U) break;
                pos += 4U + (size_t)bsz;
                continue;
            }
            size_t flen = 0;
            if (is_last) {
                flen = got - pos;
            } else {
                const uint8_t *nul = (const uint8_t *)memchr(raw + pos, 0, got - pos);
                flen = nul ? (size_t)(nul - (raw + pos)) : (got - pos);
            }
            if ((t == 't' || t == 'y') && !out->phonetic[0]) {
                append_clean_text(out->phonetic, sizeof(out->phonetic), (const char *)(raw + pos), flen, false);
            } else {
                bool markup = (t == 'h' || t == 'x' || t == 'g' || t == 'k');
                append_clean_text(out->definition, sizeof(out->definition), (const char *)(raw + pos), flen, markup);
            }
            pos += flen + (is_last ? 0U : 1U);
        }
    } else {
        // 未指定 sametypesequence 时，每段以 1 字节类型标识符开头。
        // Without sametypesequence, each field begins with a 1-byte type tag.
        size_t pos = 0;
        while (pos < got) {
            char t = (char)raw[pos++];
            if (t >= 'A' && t <= 'Z') {
                if (pos + 4U > got) break;
                uint32_t bsz = rd_be32(raw + pos);
                // 防止 32 位 pos + 4 + bsz 回绕导致死循环。
                // Prevent 32-bit wraparound infinite loop on malformed bsz values.
                if ((size_t)bsz > got - pos - 4U) break;
                pos += 4U + (size_t)bsz;
                continue;
            }
            const uint8_t *nul = (const uint8_t *)memchr(raw + pos, 0, got - pos);
            size_t flen = nul ? (size_t)(nul - (raw + pos)) : (got - pos);
            if ((t == 't' || t == 'y') && !out->phonetic[0]) {
                append_clean_text(out->phonetic, sizeof(out->phonetic), (const char *)(raw + pos), flen, false);
            } else {
                bool markup = (t == 'h' || t == 'x' || t == 'g' || t == 'k');
                append_clean_text(out->definition, sizeof(out->definition), (const char *)(raw + pos), flen, markup);
            }
            pos += flen + (nul ? 1U : 0U);
        }
    }

    if (!out->definition[0] && out->phonetic[0]) {
        snprintf(out->definition, sizeof(out->definition), "%s", out->phonetic);
    }
    if (!out->definition[0]) {
        append_clean_text(out->definition, sizeof(out->definition), (const char *)raw, got, false);
    }

    hal_psram_free(raw);
    return out->definition[0] != '\0';
}

/* ---- 二分查词实现 (.pdict & StarDict) / Binary-Search Queries ---- */

static bool query_pdict(loaded_dict_t *d, const char *key, pp_dict_match_t *out) {
    if (!ensure_slot_open(d)) return false;
    uint32_t lo = 0, hi = d->entry_count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        pdict_idx_rec_t rec;
        if (d->pdict_idx) {
            rec = d->pdict_idx[mid];
        } else {
            uint8_t raw[8];
            if (fseek(d->fp_main, 16L + (long)mid * 8L, SEEK_SET) != 0 ||
                fread(raw, 1, 8, d->fp_main) != 8) return false;
            rec.payload_offset = rd_le32(raw);
            rec.record_len     = rd_le16(raw + 4);
            rec.head_len       = raw[6];
            rec.phon_len       = raw[7];
        }

        uint64_t pos64 = (uint64_t)d->payload_file_off + (uint64_t)rec.payload_offset;
        if (pos64 > (uint64_t)LONG_MAX ||
            (d->main_file_size > 0ULL && (pos64 > d->main_file_size ||
                                          (uint64_t)rec.head_len > d->main_file_size - pos64))) {
            return false;
        }
        char head[256];
        if (fseek(d->fp_main, (long)pos64, SEEK_SET) != 0 ||
            fread(head, 1, rec.head_len, d->fp_main) != rec.head_len) return false;
        head[rec.head_len] = '\0';

        int cmp = strcmp(head, key);
        if (cmp < 0) {
            lo = mid + 1U;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            uint8_t buf[768];
            size_t to_read = rec.record_len < sizeof(buf) - 1U ? rec.record_len : sizeof(buf) - 1U;
            if (d->main_file_size > 0ULL && (uint64_t)to_read > d->main_file_size - pos64) {
                to_read = (size_t)(d->main_file_size - pos64);
            }
            if (fseek(d->fp_main, (long)pos64, SEEK_SET) != 0 ||
                fread(buf, 1, to_read, d->fp_main) != to_read) return false;
            buf[to_read] = '\0';

            if ((size_t)rec.head_len + 1U + (size_t)rec.phon_len + 1U > to_read) return false;
            // 强制校验/封口 NUL 分隔符，防止损坏 .pdict 越界串读。
            // Enforce NUL terminators at field boundaries to prevent OOB reads on corrupt .pdict payloads.
            buf[rec.head_len] = '\0';
            buf[(size_t)rec.head_len + 1U + (size_t)rec.phon_len] = '\0';
            const char *h_str = (const char *)buf;
            const char *p_str = h_str + rec.head_len + 1U;
            const char *d_str = p_str + rec.phon_len + 1U;

            memset(out, 0, sizeof(*out));
            snprintf(out->headword,   sizeof(out->headword),   "%s", h_str);
            snprintf(out->phonetic,   sizeof(out->phonetic),   "%s", p_str);
            snprintf(out->definition, sizeof(out->definition), "%s", d_str);
            {
                size_t dl = strlen(out->definition);
                if (dl > 0U) {
                    size_t back = dl;
                    while (back > 0U && ((uint8_t)out->definition[back - 1U] & 0xC0U) == 0x80U) back--;
                    if (back > 0U) {
                        uint8_t lead = (uint8_t)out->definition[back - 1U];
                        size_t need = 1U;
                        if ((lead & 0xE0U) == 0xC0U)      need = 2U;
                        else if ((lead & 0xF0U) == 0xE0U) need = 3U;
                        else if ((lead & 0xF8U) == 0xF0U) need = 4U;
                        if (dl - (back - 1U) < need) out->definition[back - 1U] = '\0';
                    }
                }
            }
            snprintf(out->dict_name,  sizeof(out->dict_name),  "%s", d->name);
            return true;
        }
    }
    return false;
}

static bool read_stardict_head_at(FILE *fp_idx, uint32_t off, char *out_head, size_t cap) {
    if (fseek(fp_idx, (long)off, SEEK_SET) != 0) return false;
    size_t got = fread(out_head, 1, cap - 1U, fp_idx);
    if (got == 0) return false;
    out_head[got] = '\0';
    return true;
}

static bool query_stardict(loaded_dict_t *d, const char *key, pp_dict_match_t *out) {
    if (!d->sd_blk_offsets || d->sd_blk_count == 0 || !ensure_slot_open(d)) return false;

    // 1. 在稀疏块锚点上执行二分查找，定位首条可能包含目标词（含大小写变体）的块。
    // 1. Binary-search sparse block anchors to locate the first block that may hold key (or case variant).
    uint32_t lo = 0, hi = d->sd_blk_count;
    char blk_head[256];
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        if (!read_stardict_head_at(d->fp_idx, d->sd_blk_offsets[mid], blk_head, sizeof(blk_head))) {
            return false;
        }
        int cmp = d->sd_raw_strcmp ? strcmp(blk_head, key) : ascii_strcasecmp(blk_head, key);
        if (cmp < 0) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }

    uint32_t start_blk = (lo > 0U) ? (lo - 1U) : 0U;
    uint32_t scan_pos  = d->sd_blk_offsets[start_blk];
    uint32_t max_steps = d->sd_stride * 3U + 8U;
    uint32_t meta_sz   = d->sd_offset_64bit ? 12U : 8U;

    bool     have_ci   = false;
    char     ci_head[64] = { 0 };
    uint32_t ci_off    = 0;
    uint32_t ci_sz     = 0;

    // 2. 在命中稀疏块内顺序读取少量记录（单次顺序缓冲），优先精确匹配并保留大小写无关兜底。
    // 2. Scan sequentially across the target sparse block; prefer exact match with case-insensitive fallback.
    uint8_t buf[2048];
    size_t  bpos = 0, blen = 0;
    if (fseek(d->fp_idx, (long)scan_pos, SEEK_SET) != 0) return false;

    for (uint32_t step = 0; step < max_steps; ++step) {
        // 确保缓冲区至少存有完整的一条词头 + 元数据（或文件末尾）
        // Refill sliding buffer so current headword + offset/size metadata stays contiguous.
        if (blen - bpos < 300U) {
            size_t rem = blen - bpos;
            if (rem > 0 && bpos > 0) memmove(buf, buf + bpos, rem);
            size_t rd = fread(buf + rem, 1, sizeof(buf) - rem - 1U, d->fp_idx);
            bpos = 0;
            blen = rem + rd;
            buf[blen] = '\0';
        }
        if (bpos >= blen) break;

        const uint8_t *nul = (const uint8_t *)memchr(buf + bpos, 0, blen - bpos);
        if (!nul) break;
        const char *head = (const char *)(buf + bpos);
        size_t hlen = (size_t)(nul - (buf + bpos));
        size_t rec_len = hlen + 1U + meta_sz;
        if (bpos + rec_len > blen) break;

        const uint8_t *meta = nul + 1;
        if (d->sd_offset_64bit && rd_be32(meta) != 0U) {
            // 拒绝超出 4GB 地址空间的高 32 位非零偏移，避免静默截断读错词条。
            // Reject 64-bit offsets with non-zero high 32-bit word instead of silently truncating.
            bpos += rec_len;
            continue;
        }
        uint32_t data_off = d->sd_offset_64bit ? rd_be32(meta + 4) : rd_be32(meta);
        uint32_t data_sz  = d->sd_offset_64bit ? rd_be32(meta + 8) : rd_be32(meta + 4);
        bpos += rec_len;

        if (d->sd_raw_strcmp) {
            int cmp = strcmp(head, key);
            if (cmp < 0) continue;
            if (cmp > 0) break;
            return decode_stardict_record(d, head, data_off, data_sz, out);
        } else {
            int ci = ascii_strcasecmp(head, key);
            if (ci < 0) continue;
            if (ci > 0) break;
            if (strcmp(head, key) == 0) {
                return decode_stardict_record(d, head, data_off, data_sz, out);
            }
            if (!have_ci) {
                have_ci = true;
                snprintf(ci_head, sizeof(ci_head), "%s", head);
                ci_off = data_off;
                ci_sz  = data_sz;
            }
        }
    }

    if (have_ci) {
        return decode_stardict_record(d, ci_head, ci_off, ci_sz, out);
    }
    return false;
}

/* ---- 递归目录扫描 / Recursive Directory Scanner ---- */

static void scan_external_dir_recursive(const char *dir_path, int depth, int *slot_idx,
                                        bool *saw_orphan_sd_file) {
    if (!dir_path || !dir_path[0] || depth > DICT_SCAN_MAX_DEPTH || *slot_idx >= MAX_LOADED_DICTS - 1) {
        return;
    }
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && *slot_idx < MAX_LOADED_DICTS - 1) {
        if (ent->d_name[0] == '.') continue;
        if (strcmp(ent->d_name, "__MACOSX") == 0) continue;

        char full[PP_MAX_PATH + 16];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;

        struct stat st;
        if (stat(full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            scan_external_dir_recursive(full, depth + 1, slot_idx, saw_orphan_sd_file);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;

        const char *ext = strrchr(ent->d_name, '.');
        if (!ext) continue;

        if (strcasecmp(ext, ".pdict") == 0) {
            if (open_pdict_file(&s_dicts[*slot_idx], full, false)) {
                (*slot_idx)++;
            }
        } else if (strcasecmp(ext, ".ifo") == 0) {
            if (open_stardict_triplet(&s_dicts[*slot_idx], full)) {
                (*slot_idx)++;
            }
        } else if (strcasecmp(ext, ".idx") == 0 || strcasecmp(ext, ".dict") == 0 ||
                   strcasecmp(ext, ".dz") == 0) {
            if (saw_orphan_sd_file) *saw_orphan_sd_file = true;
        } else if (strcasecmp(ext, ".mdx") == 0 || strcasecmp(ext, ".mdd") == 0) {
            record_issue("检测到 MDict (.mdx)，当前仅支持 .pdict 与 StarDict 格式");
        } else if (strcasecmp(ext, ".zip") == 0 || strcasecmp(ext, ".7z") == 0 ||
                   strcasecmp(ext, ".rar") == 0 || strcasecmp(ext, ".tar") == 0 ||
                   strcasecmp(ext, ".bz2") == 0) {
            record_issue("检测到压缩包，请先解压出 .pdict 或 StarDict 三件套后再放入 /Dicts");
        }
    }
    closedir(dir);
}

/* ---- 公开 API / Public API ---- */

bool pp_dict_init(const char *assets_root, const char *sd_dicts_dir) {
    pp_dict_shutdown();

    // 槽位 MAX_LOADED_DICTS - 1 固定挂载内置 starter_dict.pdict 兜底。
    // Reserve the last slot for the built-in starter_dict.pdict fallback.
    char starter_path[PP_MAX_PATH];
    snprintf(starter_path, sizeof(starter_path), "%s/starter_dict.pdict",
             assets_root && assets_root[0] ? assets_root : hal_assets_root());
    (void)open_pdict_file(&s_dicts[MAX_LOADED_DICTS - 1], starter_path, true);

    pp_dict_reload_external(sd_dicts_dir);
    return s_dicts[MAX_LOADED_DICTS - 1].active || s_status.external_count > 0;
}

void pp_dict_reload_external(const char *sd_dicts_dir) {
    for (int i = 0; i < MAX_LOADED_DICTS - 1; ++i) {
        close_dict_slot(&s_dicts[i]);
    }
    s_status.skipped_count = 0;
    s_status.last_issue[0] = '\0';

    if (!sd_dicts_dir || !sd_dicts_dir[0]) {
        s_status.sd_scanned = false;
        refresh_status_summary();
        return;
    }

    s_status.sd_scanned = true;
    int  slot_idx = 0;
    bool saw_orphan_sd = false;
    scan_external_dir_recursive(sd_dicts_dir, 0, &slot_idx, &saw_orphan_sd);
    if (slot_idx == 0 && saw_orphan_sd && !s_status.last_issue[0]) {
        record_issue("检测到 .idx/.dict 但缺少 .ifo，请确保 StarDict 三件套完整");
    }
    refresh_status_summary();
}

void pp_dict_get_status(pp_dict_status_t *out_status) {
    if (!out_status) return;
    *out_status = s_status;
}

void pp_dict_shutdown(void) {
    for (int i = 0; i < MAX_LOADED_DICTS; ++i) {
        close_dict_slot(&s_dicts[i]);
    }
    memset(&s_status, 0, sizeof(s_status));
    s_session_depth = 0;
}

bool pp_dict_lookup_exact(const char *headword_utf8, pp_dict_match_t *out_match) {
    if (!headword_utf8 || !headword_utf8[0] || !out_match) return false;
    dict_session_begin();
    bool found = false;
    for (int i = 0; i < MAX_LOADED_DICTS; ++i) {
        if (!s_dicts[i].active) continue;
        bool ok = (s_dicts[i].fmt == DICT_FMT_PDICT)
            ? query_pdict(&s_dicts[i], headword_utf8, out_match)
            : query_stardict(&s_dicts[i], headword_utf8, out_match);
        if (ok) {
            found = true;
            break;
        }
    }
    dict_session_end();
    return found;
}

static bool is_ascii_letter(uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

static void add_en_candidate(char list[][40], int *cnt, int max_cnt, const char *w) {
    if (!w || !w[0] || *cnt >= max_cnt) return;
    for (int i = 0; i < *cnt; ++i) {
        if (strcmp(list[i], w) == 0) return;
    }
    snprintf(list[*cnt], 40, "%s", w);
    (*cnt)++;
}

static bool extract_cjk_span(const pp_typeset_page_t *page, int start, int span, char *out, size_t cap) {
    if (start < 0 || start + span > (int)page->glyph_count) return false;
    size_t qpos = 0;
    for (int k = 0; k < span; ++k) {
        uint32_t cp = page->glyphs[start + k].codepoint;
        if (pp_cjk_is_open_punct(cp) || pp_cjk_is_close_punct(cp) || cp < 0x80U) {
            return false;
        }
        char u8[4];
        size_t n = pp_utf8_encode(cp, u8);
        if (qpos + n >= cap) return false;
        memcpy(out + qpos, u8, n);
        qpos += n;
    }
    if (qpos == 0) return false;
    out[qpos] = '\0';
    return true;
}

bool pp_dict_lookup_on_page(const pp_typeset_page_t *page, int glyph_index,
                            pp_dict_result_t *out_res) {
    if (!page || !out_res || glyph_index < 0 || glyph_index >= (int)page->glyph_count) {
        return false;
    }
    memset(out_res, 0, sizeof(*out_res));
    dict_session_begin();

    uint32_t cp0 = page->glyphs[glyph_index].codepoint;

    // 1. 英文单词自动扩展词边界 + 原大小写/小写/首字母大写 + 常见英语词尾还原。
    // 1. ASCII word boundary extraction + multi-case + morphological stemmer.
    if (is_ascii_letter(cp0)) {
        int s = glyph_index, e = glyph_index + 1;
        while (s > 0 && is_ascii_letter(page->glyphs[s - 1].codepoint) && (glyph_index - s) < 24) s--;
        while (e < (int)page->glyph_count && is_ascii_letter(page->glyphs[e].codepoint) && (e - s) < 32) e++;

        char orig[40] = { 0 }, lower[40] = { 0 }, title[40] = { 0 };
        int len = e - s;
        for (int i = 0; i < len; ++i) {
            char c = (char)page->glyphs[s + i].codepoint;
            orig[i]  = c;
            lower[i] = (char)tolower((unsigned char)c);
            title[i] = (i == 0) ? (char)toupper((unsigned char)c) : lower[i];
        }

        char cands[14][40];
        int  ncands = 0;
        add_en_candidate(cands, &ncands, 14, orig);
        add_en_candidate(cands, &ncands, 14, lower);
        add_en_candidate(cands, &ncands, 14, title);

        char tmp[40];
        if (len > 4 && strcmp(lower + len - 3, "ies") == 0) {
            snprintf(tmp, sizeof(tmp), "%.*sy", len - 3, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
        }
        if (len > 4 && strcmp(lower + len - 3, "ied") == 0) {
            snprintf(tmp, sizeof(tmp), "%.*sy", len - 3, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
        }
        if (len > 4 && strcmp(lower + len - 3, "ing") == 0) {
            snprintf(tmp, sizeof(tmp), "%.*s", len - 3, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
            snprintf(tmp, sizeof(tmp), "%.*se", len - 3, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
            if (len > 5 && lower[len - 4] == lower[len - 5]) {
                snprintf(tmp, sizeof(tmp), "%.*s", len - 4, lower);
                add_en_candidate(cands, &ncands, 14, tmp);
            }
        }
        if (len > 3 && strcmp(lower + len - 2, "ed") == 0) {
            snprintf(tmp, sizeof(tmp), "%.*s", len - 2, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
            snprintf(tmp, sizeof(tmp), "%.*s", len - 1, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
            if (len > 4 && lower[len - 3] == lower[len - 4]) {
                snprintf(tmp, sizeof(tmp), "%.*s", len - 3, lower);
                add_en_candidate(cands, &ncands, 14, tmp);
            }
        }
        if (len > 3 && strcmp(lower + len - 2, "es") == 0) {
            snprintf(tmp, sizeof(tmp), "%.*s", len - 2, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
            snprintf(tmp, sizeof(tmp), "%.*s", len - 1, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
        } else if (len > 2 && lower[len - 1] == 's') {
            snprintf(tmp, sizeof(tmp), "%.*s", len - 1, lower);
            add_en_candidate(cands, &ncands, 14, tmp);
        }

        for (int k = 0; k < ncands; ++k) {
            pp_dict_match_t m;
            if (pp_dict_lookup_exact(cands[k], &m)) {
                m.glyph_start = (uint16_t)s;
                m.glyph_end   = (uint16_t)e;
                out_res->candidates[out_res->count++] = m;
                out_res->found = true;
                break;
            }
        }
        dict_session_end();
        return out_res->found;
    }

    // 2. 中文免分词正向最大匹配：依次尝试 4字成语 -> 3字词 -> 2字词 -> 1单字。
    // 2. CJK forward maximum match: probe 4 -> 3 -> 2 -> 1 characters from glyph_index.
    bool has_forward_multi = false;
    for (int span = 4; span >= 1; --span) {
        char query[24];
        if (!extract_cjk_span(page, glyph_index, span, query, sizeof(query))) continue;

        pp_dict_match_t m;
        if (pp_dict_lookup_exact(query, &m) && out_res->count < PP_DICT_MAX_CANDIDATES) {
            m.glyph_start = (uint16_t)glyph_index;
            m.glyph_end   = (uint16_t)(glyph_index + span);
            out_res->candidates[out_res->count++] = m;
            out_res->found = true;
            if (span >= 2) has_forward_multi = true;
        }
    }

    // 3. 含字词回退：复用 out_res->candidates 槽位（零额外 2.8KB 栈数组），将单字候选保留在末位供 [-缩字] 切换。
    // 3. Containing-word fallback reusing out_res->candidates directly to save ~2.8 KB of stack space.
    if (!has_forward_multi) {
        bool had_single = (out_res->count == 1);
        int  extra_cnt  = 0;
        int  max_extra  = PP_DICT_MAX_CANDIDATES - (had_single ? 1 : 0);
        int  base_idx   = had_single ? 1 : 0;

        for (int span = 4; span >= 2 && extra_cnt < max_extra; --span) {
            for (int shift = 1; shift < span && extra_cnt < max_extra; ++shift) {
                int st = glyph_index - shift;
                char query[24];
                if (!extract_cjk_span(page, st, span, query, sizeof(query))) continue;

                pp_dict_match_t *dst = &out_res->candidates[base_idx + extra_cnt];
                if (pp_dict_lookup_exact(query, dst)) {
                    dst->glyph_start = (uint16_t)st;
                    dst->glyph_end   = (uint16_t)(st + span);
                    extra_cnt++;
                    break;
                }
            }
        }
        if (extra_cnt > 0) {
            if (had_single) {
                pp_dict_match_t single = out_res->candidates[0];
                for (int i = 0; i < extra_cnt; ++i) {
                    out_res->candidates[i] = out_res->candidates[i + 1];
                }
                out_res->candidates[extra_cnt] = single;
                out_res->count = (uint8_t)(extra_cnt + 1);
            } else {
                out_res->count = (uint8_t)extra_cnt;
            }
            out_res->found = true;
        }
    }

    out_res->active_idx = 0;
    dict_session_end();
    return out_res->found;
}
