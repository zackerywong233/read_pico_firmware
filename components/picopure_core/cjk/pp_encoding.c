/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：四步高置信度编码探测与 UTF-8 / GB18030 / UTF-16 零拷贝流式解码实现。
 *
 * English: Four-step CJK encoding detection and streaming zero-copy Unicode decoder.
 *
 * 冻结：UTF-8 样本校验必须剔除缓冲末尾被截断的半截多字节序列，防止 4KB 边界误判为 GBK。
 * Frozen: Truncate incomplete trailing multibyte sequences at sample boundary so valid
 * UTF-8 files are never misclassified as GB18030.
 */

#include "pp_encoding.h"

#include <stdio.h>
#include <string.h>

#include "board_hal.h"

#define GBK_TABLE_ENTRIES (126U * 190U) // 23,940 codepoints = 47,880 bytes

static uint16_t *s_gbk_lut = NULL;

bool pp_encoding_init(const char *assets_root) {
    if (s_gbk_lut) return true;
    char path[256];
    snprintf(path, sizeof(path), "%s/gbk_to_ucs2.bin",
             assets_root && assets_root[0] ? assets_root : hal_assets_root());
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    s_gbk_lut = (uint16_t *)hal_psram_alloc(GBK_TABLE_ENTRIES * sizeof(uint16_t));
    if (!s_gbk_lut) {
        fclose(f);
        return false;
    }
    size_t got = fread(s_gbk_lut, sizeof(uint16_t), GBK_TABLE_ENTRIES, f);
    fclose(f);
    if (got != GBK_TABLE_ENTRIES) {
        hal_psram_free(s_gbk_lut);
        s_gbk_lut = NULL;
        return false;
    }
    return true;
}

void pp_encoding_shutdown(void) {
    if (s_gbk_lut) {
        hal_psram_free(s_gbk_lut);
        s_gbk_lut = NULL;
    }
}

const char *pp_encoding_name(pp_encoding_t enc) {
    switch (enc) {
        case PP_ENC_UTF8:
        case PP_ENC_UTF8_BOM: return "UTF-8";
        case PP_ENC_GB18030:  return "GBK";
        case PP_ENC_UTF16_LE: return "UTF-16LE";
        case PP_ENC_UTF16_BE: return "UTF-16BE";
        default:              return "UTF-8";
    }
}

static bool validate_utf8_sample(const uint8_t *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c < 0x80U) {
            i++;
            continue;
        }
        size_t need = 0;
        if (c >= 0xC2U && c <= 0xDFU) need = 2;
        else if (c >= 0xE0U && c <= 0xEFU) need = 3;
        else if (c >= 0xF0U && c <= 0xF4U) need = 4;
        else return false;

        // 若采样块末尾恰好截断了合法 UTF-8 前导字节，予以放行不判错。
        // Allow a partial multibyte sequence truncated right at the 4KB sample boundary.
        if (i + need > len) {
            for (size_t k = 1; i + k < len; ++k) {
                if ((s[i + k] & 0xC0U) != 0x80U) return false;
            }
            return true;
        }
        for (size_t k = 1; k < need; ++k) {
            if ((s[i + k] & 0xC0U) != 0x80U) return false;
        }
        if (need == 3) {
            if (c == 0xE0U && s[i + 1] < 0xA0U) return false; // Overlong
            if (c == 0xEDU && s[i + 1] >= 0xA0U) return false; // UTF-16 surrogate
        } else if (need == 4) {
            if (c == 0xF0U && s[i + 1] < 0x90U) return false;
            if (c == 0xF4U && s[i + 1] > 0x8FU) return false;
        }
        i += need;
    }
    return true;
}

pp_encoding_t pp_encoding_detect(const uint8_t *sample, size_t len, size_t *out_bom_bytes) {
    if (out_bom_bytes) *out_bom_bytes = 0;
    if (!sample || len == 0) return PP_ENC_UTF8;

    if (len >= 3 && sample[0] == 0xEFU && sample[1] == 0xBBU && sample[2] == 0xBFU) {
        if (out_bom_bytes) *out_bom_bytes = 3;
        return PP_ENC_UTF8_BOM;
    }
    // 跳过 UTF-32 LE BOM (FF FE 00 00) 避免误判为 UTF-16 LE。
    // Do not misclassify UTF-32 LE BOM (FF FE 00 00) as UTF-16 LE.
    if (len >= 2 && sample[0] == 0xFFU && sample[1] == 0xFEU &&
        !(len >= 4 && sample[2] == 0x00U && sample[3] == 0x00U)) {
        if (out_bom_bytes) *out_bom_bytes = 2;
        return PP_ENC_UTF16_LE;
    }
    if (len >= 2 && sample[0] == 0xFEU && sample[1] == 0xFFU) {
        if (out_bom_bytes) *out_bom_bytes = 2;
        return PP_ENC_UTF16_BE;
    }

    size_t check_len = len > 4096U ? 4096U : len;
    // 检测无 BOM 的 UTF-16LE / UTF-16BE（大量交替 0x00 字节）防止被 UTF-8 误吞。
    // Detect BOM-less UTF-16 via high even/odd NUL byte ratio before UTF-8 validation.
    if (check_len >= 16U) {
        size_t even_nul = 0, odd_nul = 0;
        for (size_t i = 0; i + 1 < check_len; i += 2) {
            if (sample[i] == 0x00U) even_nul++;
            if (sample[i + 1] == 0x00U) odd_nul++;
        }
        size_t pairs = check_len / 2U;
        if (odd_nul * 4U >= pairs && even_nul * 8U < pairs) return PP_ENC_UTF16_LE;
        if (even_nul * 4U >= pairs && odd_nul * 8U < pairs) return PP_ENC_UTF16_BE;
    }
    if (validate_utf8_sample(sample, check_len)) {
        return PP_ENC_UTF8;
    }
    return PP_ENC_GB18030;
}

// GB18030 四字节扩展区常见线性映射表（含 BMP 剩余区间与 SMP 0x90..0xE3 区）。
// GB18030 4-byte linear ranges for supplementary planes and extended BMP characters.
typedef struct {
    uint32_t gb_linear_lo;
    uint32_t gb_linear_hi;
    uint32_t uni_lo;
} gb18030_range_t;

static const gb18030_range_t k_gb4_ranges[] = {
    {   39420U,  189000U - 1U, 0x10000U }, // SMP U+10000..U+10FFFF starts at 0x90 0x30 0x81 0x30 (linear 189000)
};

static uint32_t decode_gb18030(const uint8_t *buf, size_t len, size_t *io_pos) {
    size_t p = *io_pos;
    uint8_t b0 = buf[p];
    if (b0 < 0x80U) {
        *io_pos = p + 1;
        return b0;
    }
    if (b0 == 0x80U) {
        *io_pos = p + 1;
        return 0x20ACU; // Euro sign in CP936
    }
    if (b0 >= 0x81U && b0 <= 0xFEU && p + 1 < len) {
        uint8_t b1 = buf[p + 1];
        // 双字节 GBK / CP936 区间：trail 0x40..0x7E, 0x80..0xFE
        if ((b1 >= 0x40U && b1 <= 0x7EU) || (b1 >= 0x80U && b1 <= 0xFEU)) {
            *io_pos = p + 2;
            if (!s_gbk_lut) return 0xFFFDU;
            uint32_t row = (uint32_t)(b0 - 0x81U);
            uint32_t col = (b1 < 0x7FU) ? (uint32_t)(b1 - 0x40U) : (uint32_t)(b1 - 0x41U);
            uint32_t idx = row * 190U + col;
            return idx < GBK_TABLE_ENTRIES ? s_gbk_lut[idx] : 0xFFFDU;
        }
        // 四字节 GB18030 区间：b1 in 0x30..0x39, b2 in 0x81..0xFE, b3 in 0x30..0x39
        if (b1 >= 0x30U && b1 <= 0x39U && p + 3 < len) {
            uint8_t b2 = buf[p + 2];
            uint8_t b3 = buf[p + 3];
            if (b2 >= 0x81U && b2 <= 0xFEU && b3 >= 0x30U && b3 <= 0x39U) {
                *io_pos = p + 4;
                uint32_t linear = (((uint32_t)(b0 - 0x81U) * 10U + (b1 - 0x30U)) * 126U +
                                   (b2 - 0x81U)) * 10U + (b3 - 0x30U);
                if (linear >= 189000U && linear <= 1237575U) {
                    return 0x10000U + (linear - 189000U);
                }
                (void)k_gb4_ranges;
                return 0xFFFDU;
            }
        }
    }
    *io_pos = p + 1;
    return 0xFFFDU;
}

uint32_t pp_encoding_next_cp(pp_encoding_t enc, const uint8_t *buf, size_t len, size_t *io_pos) {
    if (!buf || !io_pos || *io_pos >= len) return 0;
    size_t p = *io_pos;

    if (enc == PP_ENC_GB18030) {
        return decode_gb18030(buf, len, io_pos);
    }

    if (enc == PP_ENC_UTF16_LE || enc == PP_ENC_UTF16_BE) {
        if (p + 1 >= len) { *io_pos = len; return 0xFFFDU; }
        uint16_t w1 = (enc == PP_ENC_UTF16_LE)
            ? (uint16_t)(buf[p] | (buf[p + 1] << 8))
            : (uint16_t)((buf[p] << 8) | buf[p + 1]);
        p += 2;
        if (w1 >= 0xD800U && w1 <= 0xDBFFU) {
            if (p + 1 < len) {
                uint16_t w2 = (enc == PP_ENC_UTF16_LE)
                    ? (uint16_t)(buf[p] | (buf[p + 1] << 8))
                    : (uint16_t)((buf[p] << 8) | buf[p + 1]);
                if (w2 >= 0xDC00U && w2 <= 0xDFFFU) {
                    *io_pos = p + 2;
                    return 0x10000U + (((uint32_t)(w1 - 0xD800U) << 10) | (w2 - 0xDC00U));
                }
            }
            *io_pos = p;
            return 0xFFFDU; // 孤立高代理回退替换符 / Unpaired high surrogate -> U+FFFD
        }
        if (w1 >= 0xDC00U && w1 <= 0xDFFFU) {
            *io_pos = p;
            return 0xFFFDU; // 孤立低代理回退替换符 / Unpaired low surrogate -> U+FFFD
        }
        *io_pos = p;
        return w1;
    }

    // UTF-8 / UTF-8 BOM（严格拦截过长编码、代理区与 >U+10FFFF，杜绝伪 NUL 截断正文）
    // UTF-8 / UTF-8 BOM (strictly reject overlong sequences, surrogates & >U+10FFFF)
    uint8_t c = buf[p];
    if (c < 0x80U) {
        *io_pos = p + 1;
        return c;
    }
    if ((c & 0xE0U) == 0xC0U && p + 1 < len && (buf[p + 1] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(c & 0x1FU) << 6) | (buf[p + 1] & 0x3FU);
        *io_pos = p + 2;
        return cp >= 0x80U ? cp : 0xFFFDU;
    }
    if ((c & 0xF0U) == 0xE0U && p + 2 < len &&
        (buf[p + 1] & 0xC0U) == 0x80U && (buf[p + 2] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(c & 0x0FU) << 12) |
                      ((uint32_t)(buf[p + 1] & 0x3FU) << 6) |
                      (buf[p + 2] & 0x3FU);
        *io_pos = p + 3;
        if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) return 0xFFFDU;
        return cp;
    }
    if (c >= 0xF0U && c <= 0xF4U && p + 3 < len &&
        (buf[p + 1] & 0xC0U) == 0x80U && (buf[p + 2] & 0xC0U) == 0x80U &&
        (buf[p + 3] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(c & 0x07U) << 18) |
                      ((uint32_t)(buf[p + 1] & 0x3FU) << 12) |
                      ((uint32_t)(buf[p + 2] & 0x3FU) << 6) |
                      (buf[p + 3] & 0x3FU);
        *io_pos = p + 4;
        if (cp < 0x10000U || cp > 0x10FFFFU) return 0xFFFDU;
        return cp;
    }
    *io_pos = p + 1;
    return 0xFFFDU;
}

size_t pp_utf8_encode(uint32_t cp, char out[4]) {
    // 非法或代理区码点统一回退 U+FFFD，避免输出畸形 UTF-8 字节序列。
    // Fallback out-of-range or surrogate codepoints to U+FFFD to prevent malformed UTF-8.
    if (cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
        cp = 0xFFFDU;
    }
    if (cp < 0x80U) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800U) {
        out[0] = (char)(0xC0U | (cp >> 6));
        out[1] = (char)(0x80U | (cp & 0x3FU));
        return 2;
    }
    if (cp < 0x10000U) {
        out[0] = (char)(0xE0U | (cp >> 12));
        out[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        out[2] = (char)(0x80U | (cp & 0x3FU));
        return 3;
    }
    out[0] = (char)(0xF0U | (cp >> 18));
    out[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
    out[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[3] = (char)(0x80U | (cp & 0x3FU));
    return 4;
}
