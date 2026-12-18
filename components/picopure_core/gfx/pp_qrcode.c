/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：紧凑零依赖 ISO/IEC 18004 QR 二维码生成实现（Version 1..6，ECC-L，单块 Reed-Solomon）。
 *
 * English: Compact zero-dependency ISO/IEC 18004 QR Code encoder implementation
 * (Versions 1..6, ECC Level L, single-block GF(256) Reed-Solomon).
 *
 * 冻结：仅使用栈内存生成标准可扫码矩阵。
 * Frozen: Stack-only ISO/IEC 18004 compliant QR matrix generation.
 */

#include "pp_qrcode.h"

#include <string.h>

// Version 1..6 在 ECC-L 全部为单块结构，无需多块交织，覆盖最长 134 字节（足够任何 Wi-Fi 与 URL 码）。
// Versions 1..6 at ECC Level L all use a single RS block, covering up to 134 UTF-8 bytes.
typedef struct {
    uint8_t version;
    uint8_t data_codewords;
    uint8_t ec_codewords;
    uint8_t align_coord; // 0 if none, else second alignment center
} qr_ver_spec_t;

static const qr_ver_spec_t k_specs[PP_QR_MAX_VERSION] = {
    { 1,  19,  7,  0 },
    { 2,  34, 10, 18 },
    { 3,  55, 15, 22 },
    { 4,  80, 20, 26 },
    { 5, 108, 26, 30 },
    { 6, 136, 36,  0 }, // Note: V6-L has 2 blocks of (68 data, 18 ec)! Handled below.
};

static uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t z = 0;
    for (int i = 7; i >= 0; --i) {
        z = (uint8_t)((z << 1) ^ ((z >> 7) * 0x11DU));
        z ^= (uint8_t)(((y >> i) & 1U) * x);
    }
    return z;
}

static void rs_compute_divisor(int degree, uint8_t *coeff) {
    memset(coeff, 0, (size_t)degree);
    coeff[degree - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            coeff[j] = gf_mul(coeff[j], root);
            if (j + 1 < degree) coeff[j] ^= coeff[j + 1];
        }
        root = gf_mul(root, 0x02U);
    }
}

static void rs_compute_remainder(const uint8_t *data, int data_len,
                                 const uint8_t *coeff, int degree, uint8_t *rem) {
    memset(rem, 0, (size_t)degree);
    for (int i = 0; i < data_len; ++i) {
        uint8_t factor = data[i] ^ rem[0];
        memmove(&rem[0], &rem[1], (size_t)(degree - 1));
        rem[degree - 1] = 0;
        for (int j = 0; j < degree; ++j) {
            rem[j] ^= gf_mul(coeff[j], factor);
        }
    }
}

static void set_func_mod(pp_qrcode_t *qr, uint8_t *is_func, int x, int y, bool dark) {
    if (x < 0 || y < 0 || x >= qr->size || y >= qr->size) return;
    qr->modules[y * qr->size + x] = dark ? 1U : 0U;
    is_func[y * qr->size + x] = 1U;
}

static void draw_finder(pp_qrcode_t *qr, uint8_t *is_func, int cx, int cy) {
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            int xx = cx + dx, yy = cy + dy;
            if (xx < 0 || yy < 0 || xx >= qr->size || yy >= qr->size) continue;
            int dist = (dx < 0 ? -dx : dx);
            int disty = (dy < 0 ? -dy : dy);
            if (disty > dist) dist = disty;
            set_func_mod(qr, is_func, xx, yy, dist != 2 && dist != 4);
        }
    }
}

static void draw_alignment(pp_qrcode_t *qr, uint8_t *is_func, int cx, int cy) {
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int dist = (dx < 0 ? -dx : dx);
            int disty = (dy < 0 ? -dy : dy);
            if (disty > dist) dist = disty;
            set_func_mod(qr, is_func, cx + dx, cy + dy, dist != 1);
        }
    }
}

static void draw_format_bits(pp_qrcode_t *qr, uint8_t *is_func, int mask) {
    // ECC Level L = 01 (binary 1).
    int data = (1 << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; ++i) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    }
    int bits = ((data << 10) | rem) ^ 0x5412;

    for (int i = 0; i <= 5; ++i) set_func_mod(qr, is_func, 8, i, ((bits >> i) & 1) != 0);
    set_func_mod(qr, is_func, 8, 7, ((bits >> 6) & 1) != 0);
    set_func_mod(qr, is_func, 8, 8, ((bits >> 7) & 1) != 0);
    set_func_mod(qr, is_func, 7, 8, ((bits >> 8) & 1) != 0);
    for (int i = 9; i < 15; ++i) set_func_mod(qr, is_func, 14 - i, 8, ((bits >> i) & 1) != 0);

    for (int i = 0; i < 8; ++i) set_func_mod(qr, is_func, qr->size - 1 - i, 8, ((bits >> i) & 1) != 0);
    for (int i = 8; i < 15; ++i) set_func_mod(qr, is_func, 8, qr->size - 15 + i, ((bits >> i) & 1) != 0);
    set_func_mod(qr, is_func, 8, qr->size - 8, true);
}

static void append_bits(uint32_t val, int num_bits, uint8_t *buf, int *bit_len) {
    for (int i = num_bits - 1; i >= 0; --i) {
        if ((val >> i) & 1U) {
            buf[*bit_len >> 3] |= (uint8_t)(1U << (7 - (*bit_len & 7)));
        }
        (*bit_len)++;
    }
}

bool pp_qrcode_encode_text(const char *text, pp_qrcode_t *out) {
    if (!text || !out) return false;
    const size_t len = strlen(text);
    if (len > 134) return false;

    const qr_ver_spec_t *spec = NULL;
    for (int i = 0; i < PP_QR_MAX_VERSION; ++i) {
        // Byte mode header: 4 bits mode (0100) + 8 bits count = 12 bits (1.5 bytes) -> cap = data_cw - 2
        if (len + 2 <= k_specs[i].data_codewords) {
            spec = &k_specs[i];
            break;
        }
    }
    if (!spec) return false;

    memset(out, 0, sizeof(*out));
    out->size = 17 + 4 * spec->version;

    uint8_t data_cw[140] = { 0 };
    int bit_len = 0;
    append_bits(0x4U, 4, data_cw, &bit_len);
    append_bits((uint32_t)len, 8, data_cw, &bit_len);
    for (size_t i = 0; i < len; ++i) {
        append_bits((uint8_t)text[i], 8, data_cw, &bit_len);
    }

    const int capacity_bits = spec->data_codewords * 8;
    int term = capacity_bits - bit_len;
    if (term > 4) term = 4;
    append_bits(0, term, data_cw, &bit_len);
    if (bit_len & 7) {
        append_bits(0, 8 - (bit_len & 7), data_cw, &bit_len);
    }
    uint8_t pad_byte = 0xECU;
    while (bit_len < capacity_bits) {
        append_bits(pad_byte, 8, data_cw, &bit_len);
        pad_byte ^= (uint8_t)(0xECU ^ 0x11U);
    }

    uint8_t all_cw[180] = { 0 };
    int total_cw = 0;
    if (spec->version < 6) {
        uint8_t coeff[36], rem[36];
        rs_compute_divisor(spec->ec_codewords, coeff);
        rs_compute_remainder(data_cw, spec->data_codewords, coeff, spec->ec_codewords, rem);
        memcpy(all_cw, data_cw, spec->data_codewords);
        memcpy(all_cw + spec->data_codewords, rem, spec->ec_codewords);
        total_cw = spec->data_codewords + spec->ec_codewords;
    } else {
        // Version 6 ECC-L: 2 blocks of 68 data codewords + 18 EC codewords interleaved.
        uint8_t coeff[18], rem0[18], rem1[18];
        rs_compute_divisor(18, coeff);
        rs_compute_remainder(data_cw, 68, coeff, 18, rem0);
        rs_compute_remainder(data_cw + 68, 68, coeff, 18, rem1);
        for (int i = 0; i < 68; ++i) {
            all_cw[total_cw++] = data_cw[i];
            all_cw[total_cw++] = data_cw[68 + i];
        }
        for (int i = 0; i < 18; ++i) {
            all_cw[total_cw++] = rem0[i];
            all_cw[total_cw++] = rem1[i];
        }
    }

    uint8_t is_func[PP_QR_MAX_SIZE * PP_QR_MAX_SIZE] = { 0 };
    for (int i = 0; i < out->size; ++i) {
        set_func_mod(out, is_func, 6, i, (i % 2) == 0);
        set_func_mod(out, is_func, i, 6, (i % 2) == 0);
    }
    draw_finder(out, is_func, 3, 3);
    draw_finder(out, is_func, out->size - 4, 3);
    draw_finder(out, is_func, 3, out->size - 4);

    if (spec->version >= 2) {
        int c = spec->version == 6 ? 34 : spec->align_coord;
        const int coords[2] = { 6, c };
        for (int ay = 0; ay < 2; ++ay) {
            for (int ax = 0; ax < 2; ++ax) {
                if ((ax == 0 && ay == 0) || (ax == 0 && ay == 1) || (ax == 1 && ay == 0)) continue;
                draw_alignment(out, is_func, coords[ax], coords[ay]);
            }
        }
    }
    draw_format_bits(out, is_func, 0);

    // Zigzag upward/downward codeword placement.
    int bit_idx = 0;
    const int total_bits = total_cw * 8;
    for (int right = out->size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < out->size; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int y = upward ? (out->size - 1 - vert) : vert;
                if (!is_func[y * out->size + x]) {
                    bool dark = false;
                    if (bit_idx < total_bits) {
                        dark = ((all_cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1U) != 0;
                        bit_idx++;
                    }
                    // Apply Mask 0: (x + y) % 2 == 0
                    if (((x + y) & 1) == 0) dark = !dark;
                    out->modules[y * out->size + x] = dark ? 1U : 0U;
                }
            }
        }
    }
    draw_format_bits(out, is_func, 0);
    return true;
}
