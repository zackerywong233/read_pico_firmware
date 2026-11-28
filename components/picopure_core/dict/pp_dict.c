/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：.pdict 与未压缩 StarDict 二分查词器及免分词正向最大匹配实现。
 *
 * English: Binary-search lookup engine for .pdict and uncompressed StarDict
 * (.ifo/.idx/.dict) with segmentation-free CJK forward maximum matching.
 *
 * 冻结：优先查询用户放入 /sdcard/Dicts 的词典，未命中回退内置 starter_dict.pdict。
 * Frozen: Query user dictionaries in /sdcard/Dicts first, then fall back to built-in starter_dict.pdict.
 */

#include "pp_dict.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "board_hal.h"
#include "pp_encoding.h"

#define MAX_LOADED_DICTS 4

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
    bool      active;
    bool      is_builtin;
    dict_fmt_t fmt;
    FILE     *fp_main;                 ///< .pdict 文件或 StarDict .dict 文件
    FILE     *fp_idx;                  ///< StarDict .idx 文件
    uint32_t  entry_count;
    uint32_t  payload_file_off;        ///< .pdict 数据段在文件中的起始偏移
    pdict_idx_rec_t *pdict_idx;        ///< 常驻 PSRAM 的紧凑 8B/词 索引表（若 <= 64K 词）
    // StarDict 索引扫描表（驻留偏移数组供二分查找）
    uint32_t *sd_idx_offsets;          ///< StarDict 每条记录在 .idx 文件中的偏移
    bool      sd_offset_64bit;
} loaded_dict_t;

static loaded_dict_t s_dicts[MAX_LOADED_DICTS];

static uint16_t rd_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void close_dict_slot(loaded_dict_t *d) {
    if (!d) return;
    if (d->fp_main) fclose(d->fp_main);
    if (d->fp_idx) fclose(d->fp_idx);
    if (d->pdict_idx) hal_psram_free(d->pdict_idx);
    if (d->sd_idx_offsets) hal_psram_free(d->sd_idx_offsets);
    memset(d, 0, sizeof(*d));
}

static bool open_pdict_file(loaded_dict_t *slot, const char *path, bool is_builtin) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    uint8_t hdr[16];
    if (fread(hdr, 1, 16, f) != 16 || memcmp(hdr, "PDCT", 4) != 0 || rd_le16(hdr + 4) != 1) {
        fclose(f);
        return false;
    }
    uint32_t count = rd_le32(hdr + 8);
    if (count == 0 || count > 500000U) {
        fclose(f);
        return false;
    }

    close_dict_slot(slot);
    slot->active           = true;
    slot->is_builtin       = is_builtin;
    slot->fmt              = DICT_FMT_PDICT;
    slot->fp_main          = f;
    slot->entry_count      = count;
    slot->payload_file_off = 16U + count * 8U;

    // 若词条数 <= 40,000（索引表 <= 320KB），常驻 PSRAM 加速二分查找至微秒级。
    // Keep compact 8-byte index records in PSRAM when <= 40k entries.
    if (count <= 40000U) {
        slot->pdict_idx = (pdict_idx_rec_t *)hal_psram_alloc(count * sizeof(pdict_idx_rec_t));
        if (slot->pdict_idx) {
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t raw[8];
                if (fread(raw, 1, 8, f) != 8) {
                    hal_psram_free(slot->pdict_idx);
                    slot->pdict_idx = NULL;
                    break;
                }
                slot->pdict_idx[i].payload_offset = rd_le32(raw);
                slot->pdict_idx[i].record_len     = rd_le16(raw + 4);
                slot->pdict_idx[i].head_len       = raw[6];
                slot->pdict_idx[i].phon_len       = raw[7];
            }
        }
    }
    return true;
}

static bool open_stardict_triplet(loaded_dict_t *slot, const char *ifo_path) {
    char stem[PP_MAX_PATH];
    strncpy(stem, ifo_path, sizeof(stem) - 1);
    stem[sizeof(stem) - 1] = '\0';
    char *dot = strrchr(stem, '.');
    if (!dot || strcasecmp(dot, ".ifo") != 0) return false;
    *dot = '\0';

    char idx_path[PP_MAX_PATH + 8], dict_path[PP_MAX_PATH + 8];
    snprintf(idx_path, sizeof(idx_path), "%s.idx", stem);
    snprintf(dict_path, sizeof(dict_path), "%s.dict", stem);

    FILE *f_ifo = fopen(ifo_path, "rb");
    if (!f_ifo) return false;
    char ifo_buf[1024] = { 0 };
    size_t n = fread(ifo_buf, 1, sizeof(ifo_buf) - 1, f_ifo);
    fclose(f_ifo);
    ifo_buf[n] = '\0';

    uint32_t wordcount = 0;
    bool bits64 = (strstr(ifo_buf, "idxoffsetbits=64") != NULL);
    const char *wc = strstr(ifo_buf, "wordcount=");
    if (wc) wordcount = (uint32_t)strtoul(wc + 10, NULL, 10);
    if (wordcount == 0 || wordcount > 200000U) return false;

    FILE *f_idx = fopen(idx_path, "rb");
    FILE *f_dict = fopen(dict_path, "rb");
    if (!f_idx || !f_dict) {
        if (f_idx) fclose(f_idx);
        if (f_dict) fclose(f_dict);
        return false;
    }

    uint32_t *offs = (uint32_t *)hal_psram_alloc(wordcount * sizeof(uint32_t));
    if (!offs) {
        fclose(f_idx);
        fclose(f_dict);
        return false;
    }

    const size_t io_cap = 8192U;
    uint8_t *io_buf = (uint8_t *)hal_psram_alloc(io_cap);
    if (!io_buf) {
        hal_psram_free(offs);
        fclose(f_idx);
        fclose(f_dict);
        return false;
    }

    uint32_t actual = 0;
    uint32_t cur_pos = 0;
    uint32_t meta_bytes = bits64 ? 12U : 8U;
    size_t buf_pos = 0, buf_len = 0;
    int skip_rem = 0;
    bool in_word = true;

    while (actual < wordcount) {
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
            offs[actual] = cur_pos;
            in_word = false;
        }
        cur_pos++;
        if (b == 0) {
            skip_rem = (int)meta_bytes;
        }
    }
    hal_psram_free(io_buf);
    if (actual == 0) {
        hal_psram_free(offs);
        fclose(f_idx);
        fclose(f_dict);
        return false;
    }

    close_dict_slot(slot);
    slot->active          = true;
    slot->is_builtin      = false;
    slot->fmt             = DICT_FMT_STARDICT;
    slot->fp_main         = f_dict;
    slot->fp_idx          = f_idx;
    slot->entry_count     = actual;
    slot->sd_idx_offsets  = offs;
    slot->sd_offset_64bit = bits64;
    return true;
}

static bool query_pdict(loaded_dict_t *d, const char *key, pp_dict_match_t *out) {
    uint32_t lo = 0, hi = d->entry_count;
    const size_t key_len = strlen(key);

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

        char head[256];
        if (fseek(d->fp_main, (long)(d->payload_file_off + rec.payload_offset), SEEK_SET) != 0 ||
            fread(head, 1, rec.head_len, d->fp_main) != rec.head_len) return false;
        head[rec.head_len] = '\0';

        int cmp = strcmp(head, key);
        if (cmp < 0) {
            lo = mid + 1U;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            (void)key_len;
            uint8_t buf[768];
            size_t to_read = rec.record_len < sizeof(buf) - 1 ? rec.record_len : sizeof(buf) - 1;
            if (fseek(d->fp_main, (long)(d->payload_file_off + rec.payload_offset), SEEK_SET) != 0 ||
                fread(buf, 1, to_read, d->fp_main) != to_read) return false;
            buf[to_read] = '\0';

            const char *h_str = (const char *)buf;
            const char *p_str = h_str + rec.head_len + 1;
            const char *d_str = p_str + rec.phon_len + 1;

            memset(out, 0, sizeof(*out));
            strncpy(out->headword, h_str, sizeof(out->headword) - 1);
            strncpy(out->phonetic, p_str, sizeof(out->phonetic) - 1);
            strncpy(out->definition, d_str, sizeof(out->definition) - 1);
            return true;
        }
    }
    return false;
}

static bool query_stardict(loaded_dict_t *d, const char *key, pp_dict_match_t *out) {
    uint32_t lo = 0, hi = d->entry_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        uint8_t ibuf[280];
        if (fseek(d->fp_idx, (long)d->sd_idx_offsets[mid], SEEK_SET) != 0) return false;
        size_t got = fread(ibuf, 1, sizeof(ibuf) - 1, d->fp_idx);
        if (got < 9) return false;
        ibuf[got] = 0;

        const char *head = (const char *)ibuf;
        size_t hlen = strlen(head);
        int cmp = strcasecmp(head, key);
        if (cmp == 0) cmp = strcmp(head, key);

        if (cmp < 0) {
            lo = mid + 1U;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            const uint8_t *meta = ibuf + hlen + 1;
            uint32_t data_off = d->sd_offset_64bit ? rd_be32(meta + 4) : rd_be32(meta);
            uint32_t data_sz  = d->sd_offset_64bit ? rd_be32(meta + 8) : rd_be32(meta + 4);
            if (data_sz >= sizeof(out->definition)) data_sz = sizeof(out->definition) - 1;

            memset(out, 0, sizeof(*out));
            strncpy(out->headword, head, sizeof(out->headword) - 1);
            if (fseek(d->fp_main, (long)data_off, SEEK_SET) != 0 ||
                fread(out->definition, 1, data_sz, d->fp_main) != data_sz) return false;
            out->definition[data_sz] = '\0';
            return true;
        }
    }
    return false;
}

bool pp_dict_init(const char *assets_root, const char *sd_dicts_dir) {
    pp_dict_shutdown();

    // 槽位 MAX_LOADED_DICTS - 1 固定挂载内置 starter_dict.pdict 兜底。
    // Reserve the last slot for the built-in starter_dict.pdict fallback.
    char starter_path[PP_MAX_PATH];
    snprintf(starter_path, sizeof(starter_path), "%s/starter_dict.pdict",
             assets_root && assets_root[0] ? assets_root : hal_assets_root());
    (void)open_pdict_file(&s_dicts[MAX_LOADED_DICTS - 1], starter_path, true);

    pp_dict_reload_external(sd_dicts_dir);
    return s_dicts[MAX_LOADED_DICTS - 1].active;
}

void pp_dict_reload_external(const char *sd_dicts_dir) {
    for (int i = 0; i < MAX_LOADED_DICTS - 1; ++i) {
        close_dict_slot(&s_dicts[i]);
    }
    if (!sd_dicts_dir || !sd_dicts_dir[0]) return;
    DIR *dir = opendir(sd_dicts_dir);
    if (!dir) return;

    int slot_idx = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && slot_idx < MAX_LOADED_DICTS - 1) {
        if (ent->d_name[0] == '.') continue;
        const char *ext = strrchr(ent->d_name, '.');
        if (!ext) continue;
        char full[PP_MAX_PATH];
        snprintf(full, sizeof(full), "%s/%s", sd_dicts_dir, ent->d_name);
        if (strcasecmp(ext, ".pdict") == 0) {
            if (open_pdict_file(&s_dicts[slot_idx], full, false)) slot_idx++;
        } else if (strcasecmp(ext, ".ifo") == 0) {
            if (open_stardict_triplet(&s_dicts[slot_idx], full)) slot_idx++;
        }
    }
    closedir(dir);
}

void pp_dict_shutdown(void) {
    for (int i = 0; i < MAX_LOADED_DICTS; ++i) {
        close_dict_slot(&s_dicts[i]);
    }
}

bool pp_dict_lookup_exact(const char *headword_utf8, pp_dict_match_t *out_match) {
    if (!headword_utf8 || !headword_utf8[0] || !out_match) return false;
    for (int i = 0; i < MAX_LOADED_DICTS; ++i) {
        if (!s_dicts[i].active) continue;
        bool ok = (s_dicts[i].fmt == DICT_FMT_PDICT)
            ? query_pdict(&s_dicts[i], headword_utf8, out_match)
            : query_stardict(&s_dicts[i], headword_utf8, out_match);
        if (ok) return true;
    }
    return false;
}

static bool is_ascii_letter(uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

bool pp_dict_lookup_on_page(const pp_typeset_page_t *page, int glyph_index,
                            pp_dict_result_t *out_res) {
    if (!page || !out_res || glyph_index < 0 || glyph_index >= (int)page->glyph_count) {
        return false;
    }
    memset(out_res, 0, sizeof(*out_res));

    uint32_t cp0 = page->glyphs[glyph_index].codepoint;

    // 1. 英文单词自动扩展词边界 + 常见词尾 (-s / -es / -ed / -ing) 词干还原查询。
    // 1. ASCII word boundary extraction + basic morphological stemmer.
    if (is_ascii_letter(cp0)) {
        int s = glyph_index, e = glyph_index + 1;
        while (s > 0 && is_ascii_letter(page->glyphs[s - 1].codepoint) && (glyph_index - s) < 24) s--;
        while (e < (int)page->glyph_count && is_ascii_letter(page->glyphs[e].codepoint) && (e - s) < 32) e++;

        char lower[40] = { 0 };
        int len = e - s;
        for (int i = 0; i < len; ++i) {
            lower[i] = (char)tolower((int)page->glyphs[s + i].codepoint);
        }
        lower[len] = '\0';

        const char *stems[4] = { lower, NULL, NULL, NULL };
        char s1[40] = { 0 }, s2[40] = { 0 }, s3[40] = { 0 };
        if (len > 4 && strcmp(lower + len - 3, "ing") == 0) {
            memcpy(s1, lower, (size_t)(len - 3)); stems[1] = s1;
        } else if (len > 3 && strcmp(lower + len - 2, "ed") == 0) {
            memcpy(s1, lower, (size_t)(len - 2)); stems[1] = s1;
        }
        if (len > 3 && strcmp(lower + len - 2, "es") == 0) {
            memcpy(s2, lower, (size_t)(len - 2)); stems[2] = s2;
        } else if (len > 2 && lower[len - 1] == 's') {
            memcpy(s3, lower, (size_t)(len - 1)); stems[3] = s3;
        }

        for (int k = 0; k < 4; ++k) {
            if (!stems[k]) continue;
            pp_dict_match_t m;
            if (pp_dict_lookup_exact(stems[k], &m)) {
                m.glyph_start = (uint16_t)s;
                m.glyph_end   = (uint16_t)e;
                out_res->candidates[out_res->count++] = m;
                out_res->found = true;
                break;
            }
        }
        return out_res->found;
    }

    // 2. 中文免分词正向最大匹配：依次尝试 4字成语 -> 3字词 -> 2字词 -> 1单字，
    //    并收集全部命中的候选以便底部 [-缩字] / [+扩词] 顺滑切换！
    // 2. CJK forward maximum match: probe 4 -> 3 -> 2 -> 1 characters and collect
    //    all matched lengths so [-Shrink] and [+Expand] work instantaneously!
    for (int span = 4; span >= 1; --span) {
        if (glyph_index + span > (int)page->glyph_count) continue;
        char query[24];
        size_t qpos = 0;
        bool valid = true;
        for (int k = 0; k < span; ++k) {
            uint32_t cp = page->glyphs[glyph_index + k].codepoint;
            if (pp_cjk_is_open_punct(cp) || pp_cjk_is_close_punct(cp) || cp < 0x80U) {
                valid = false;
                break;
            }
            char u8[4];
            size_t n = pp_utf8_encode(cp, u8);
            memcpy(query + qpos, u8, n);
            qpos += n;
        }
        if (!valid || qpos == 0) continue;
        query[qpos] = '\0';

        pp_dict_match_t m;
        if (pp_dict_lookup_exact(query, &m) && out_res->count < PP_DICT_MAX_CANDIDATES) {
            m.glyph_start = (uint16_t)glyph_index;
            m.glyph_end   = (uint16_t)(glyph_index + span);
            out_res->candidates[out_res->count++] = m;
            out_res->found = true;
        }
    }
    out_res->active_idx = 0; // 默认高亮最长匹配项 / Default to longest match
    return out_res->found;
}
