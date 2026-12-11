/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：零外部加密库依赖的多 Wi-Fi 凭证表、扫描匹配排序器与硬件 UID 绑定 AES-256-GCM 保险库。
 *
 * English: Zero-dependency multi-Wi-Fi credential store, 2.4GHz scan ranker, and
 * hardware-UID-bound FIPS 197 / SP 800-38D AES-256-GCM + FIPS 180-4 SHA-256 vault.
 *
 * 冻结：严格保持纯标准 C11 实现，确保 ESP32-S3 真机与宿主机回归测试 100% 共享同源算法。
 * Frozen: Pure C11 implementation shared identically between ESP32-S3 and host tests.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "pp_wifi_vault.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ---- 字节序与常量时间工具 / Endianness & Constant-Time Helpers ---- */

static inline uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFFU);
}

static inline uint32_t load_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32U - n));
}

static void secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0U) return;
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0U;
    }
}

static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    if (!a || !b) return false;
    uint8_t diff = 0U;
    for (size_t i = 0; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0U;
}

void pp_secure_zero(void *ptr, size_t len) {
    secure_zero(ptr, len);
}

bool pp_ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    return ct_equal(a, b, len);
}

/* ---- FIPS 180-4 SHA-256 / Standard SHA-256 ---- */

static const uint32_t k_sha256_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static void sha256_compress(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = load_be32(block + (size_t)i * 4U);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7U) ^ rotr32(w[i - 15], 18U) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17U) ^ rotr32(w[i - 2], 19U) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1  = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        uint32_t ch  = (e & f) ^ ((~e) & g);
        uint32_t t1  = h + S1 + ch + k_sha256_k[i] + w[i];
        uint32_t S0  = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2  = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void pp_sha256_init(pp_sha256_ctx_t *ctx) {
    if (!ctx) return;
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
    ctx->total_len = 0ULL;
    ctx->buf_len   = 0U;
}

void pp_sha256_update(pp_sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
    if (!ctx || (!data && len > 0U)) return;
    if (len == 0U) return;
    ctx->total_len += (uint64_t)len;
    size_t off = 0U;
    if (ctx->buf_len > 0U) {
        size_t need = 64U - ctx->buf_len;
        size_t take = (len < need) ? len : need;
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        off += take;
        if (ctx->buf_len == 64U) {
            sha256_compress(ctx->state, ctx->buf);
            ctx->buf_len = 0U;
        }
    }
    while (len - off >= 64U) {
        sha256_compress(ctx->state, data + off);
        off += 64U;
    }
    if (off < len) {
        size_t rem = len - off;
        memcpy(ctx->buf, data + off, rem);
        ctx->buf_len = rem;
    }
}

void pp_sha256_final(pp_sha256_ctx_t *ctx, uint8_t out_digest[32]) {
    if (!ctx || !out_digest) return;
    uint8_t tail[64];
    memset(tail, 0, sizeof(tail));
    if (ctx->buf_len > 0U) {
        memcpy(tail, ctx->buf, ctx->buf_len);
    }
    tail[ctx->buf_len] = 0x80U;
    if (ctx->buf_len >= 56U) {
        sha256_compress(ctx->state, tail);
        memset(tail, 0, sizeof(tail));
    }
    uint64_t bit_len = ctx->total_len * 8ULL;
    store_be32(tail + 56, (uint32_t)(bit_len >> 32));
    store_be32(tail + 60, (uint32_t)(bit_len & 0xFFFFFFFFULL));
    sha256_compress(ctx->state, tail);
    for (int i = 0; i < 8; ++i) {
        store_be32(out_digest + (size_t)i * 4U, ctx->state[i]);
    }
    secure_zero(ctx, sizeof(*ctx));
    secure_zero(tail, sizeof(tail));
}

void pp_sha256(const uint8_t *data, size_t len, uint8_t out_digest[32]) {
    pp_sha256_ctx_t ctx;
    pp_sha256_init(&ctx);
    pp_sha256_update(&ctx, data, len);
    pp_sha256_final(&ctx, out_digest);
}

bool pp_validate_font_magic(const uint8_t *hdr, size_t hdr_len, size_t file_size) {
    if (!hdr || hdr_len < 4U || file_size < 1024U) return false;
    // 明确拦截 WOFF / WOFF2 网页压缩字体（stb_truetype 仅支持原生 TTF/OTF/TTC）。
    // Reject WOFF / WOFF2 compressed web fonts unsupported by stb_truetype.
    if (memcmp(hdr, "wOFF", 4U) == 0 || memcmp(hdr, "wOF2", 4U) == 0) return false;
    if (hdr[0] == 0x00U && hdr[1] == 0x01U && hdr[2] == 0x00U && hdr[3] == 0x00U) return true;
    if (memcmp(hdr, "true", 4U) == 0) return true;
    if (memcmp(hdr, "OTTO", 4U) == 0) return true;
    if (memcmp(hdr, "ttcf", 4U) == 0) return true;
    return false;
}

static bool ascii_ext_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

bool pp_is_wallpaper_filename(const char *filename) {
    if (!filename || !filename[0] || filename[0] == '.') return false;
    const char *ext = strrchr(filename, '.');
    if (!ext || ext == filename) return false;
    return ascii_ext_eq(ext, ".jpg") || ascii_ext_eq(ext, ".jpeg") ||
           ascii_ext_eq(ext, ".png") || ascii_ext_eq(ext, ".bmp");
}

bool pp_validate_wallpaper_file(const char *filename, const uint8_t *hdr, size_t hdr_len, size_t file_size) {
    if (!pp_is_wallpaper_filename(filename)) return false;
    if (!hdr || file_size <= 16U || file_size > PP_WALLPAPER_MAX_BYTES) return false;
    // 仅接受与锁屏解码器匹配的原生 JPEG / PNG / BMP 魔数。
    // Accept only native JPEG / PNG / BMP magic signatures supported by the lockscreen decoder.
    if (hdr_len >= 3U && hdr[0] == 0xFFU && hdr[1] == 0xD8U && hdr[2] == 0xFFU) return true;
    if (hdr_len >= 8U && memcmp(hdr, "\x89PNG\r\n\x1a\n", 8U) == 0) return true;
    if (hdr_len >= 2U && hdr[0] == 'B' && hdr[1] == 'M') return true;
    return false;
}

/* ---- FIPS 197 AES-256 与 SP 800-38D GCM / AES-256-GCM ---- */

static const uint8_t k_aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static inline uint8_t aes_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1BU : 0x00U));
}

static void aes256_key_expand(const uint8_t key[32], uint8_t rk[240]) {
    static const uint8_t rcon[8] = { 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40 };
    memcpy(rk, key, 32U);
    uint8_t tmp[4];
    int rcon_idx = 1;
    for (int bytes = 32; bytes < 240; bytes += 4) {
        memcpy(tmp, rk + bytes - 4, 4U);
        if ((bytes % 32) == 0) {
            uint8_t t = tmp[0];
            tmp[0] = (uint8_t)(k_aes_sbox[tmp[1]] ^ rcon[rcon_idx++]);
            tmp[1] = k_aes_sbox[tmp[2]];
            tmp[2] = k_aes_sbox[tmp[3]];
            tmp[3] = k_aes_sbox[t];
        } else if ((bytes % 32) == 16) {
            tmp[0] = k_aes_sbox[tmp[0]];
            tmp[1] = k_aes_sbox[tmp[1]];
            tmp[2] = k_aes_sbox[tmp[2]];
            tmp[3] = k_aes_sbox[tmp[3]];
        }
        for (int j = 0; j < 4; ++j) {
            rk[bytes + j] = (uint8_t)(rk[bytes - 32 + j] ^ tmp[j]);
        }
    }
}

static void aes256_encrypt_block(const uint8_t rk[240], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = (uint8_t)(in[i] ^ rk[i]);

    for (int round = 1; round <= 14; ++round) {
        // SubBytes + ShiftRows
        uint8_t t[16];
        t[0]  = k_aes_sbox[s[0]];  t[1]  = k_aes_sbox[s[5]];
        t[2]  = k_aes_sbox[s[10]]; t[3]  = k_aes_sbox[s[15]];
        t[4]  = k_aes_sbox[s[4]];  t[5]  = k_aes_sbox[s[9]];
        t[6]  = k_aes_sbox[s[14]]; t[7]  = k_aes_sbox[s[3]];
        t[8]  = k_aes_sbox[s[8]];  t[9]  = k_aes_sbox[s[13]];
        t[10] = k_aes_sbox[s[2]];  t[11] = k_aes_sbox[s[7]];
        t[12] = k_aes_sbox[s[12]]; t[13] = k_aes_sbox[s[1]];
        t[14] = k_aes_sbox[s[6]];  t[15] = k_aes_sbox[s[11]];

        const uint8_t *rkp = rk + (size_t)round * 16U;
        if (round < 14) {
            // MixColumns + AddRoundKey
            for (int c = 0; c < 4; ++c) {
                uint8_t *col = t + c * 4;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[c * 4 + 0] = (uint8_t)(a0 ^ xr ^ aes_xtime((uint8_t)(a0 ^ a1)) ^ rkp[c * 4 + 0]);
                s[c * 4 + 1] = (uint8_t)(a1 ^ xr ^ aes_xtime((uint8_t)(a1 ^ a2)) ^ rkp[c * 4 + 1]);
                s[c * 4 + 2] = (uint8_t)(a2 ^ xr ^ aes_xtime((uint8_t)(a2 ^ a3)) ^ rkp[c * 4 + 2]);
                s[c * 4 + 3] = (uint8_t)(a3 ^ xr ^ aes_xtime((uint8_t)(a3 ^ a0)) ^ rkp[c * 4 + 3]);
            }
        } else {
            for (int i = 0; i < 16; ++i) {
                s[i] = (uint8_t)(t[i] ^ rkp[i]);
            }
        }
        secure_zero(t, sizeof(t));
    }
    memcpy(out, s, 16U);
    secure_zero(s, sizeof(s));
}

// GF(2^128) 乘法（NIST SP 800-38D Algorithm 1） / GF(2^128) multiply for GHASH
static void gcm_gf_mul(const uint8_t x[16], const uint8_t y[16], uint8_t out[16]) {
    uint8_t z[16];
    uint8_t v[16];
    memset(z, 0, sizeof(z));
    memcpy(v, y, sizeof(v));

    for (int i = 0; i < 128; ++i) {
        uint8_t bit = (uint8_t)((x[i >> 3] >> (7 - (i & 7))) & 1U);
        uint8_t mask = (uint8_t)(0U - bit);
        for (int b = 0; b < 16; ++b) {
            z[b] ^= (uint8_t)(v[b] & mask);
        }
        uint8_t lsb = (uint8_t)(v[15] & 1U);
        for (int b = 15; b > 0; --b) {
            v[b] = (uint8_t)((v[b] >> 1) | ((v[b - 1] & 1U) << 7));
        }
        v[0] = (uint8_t)((v[0] >> 1) ^ ((uint8_t)(0U - lsb) & 0xE1U));
    }
    memcpy(out, z, 16U);
    secure_zero(z, sizeof(z));
    secure_zero(v, sizeof(v));
}

static void gcm_ghash_update(uint8_t y[16], const uint8_t h[16], const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t chunk = (len - off >= 16U) ? 16U : (len - off);
        for (size_t i = 0; i < chunk; ++i) {
            y[i] ^= data[off + i];
        }
        uint8_t next[16];
        gcm_gf_mul(y, h, next);
        memcpy(y, next, 16U);
        off += chunk;
    }
}

bool pp_aes256_gcm_crypt(bool encrypt,
                         const uint8_t key[32],
                         const uint8_t iv[12],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *in, size_t len,
                         uint8_t *out,
                         uint8_t tag[16]) {
    if (!key || !iv || !tag || (aad_len > 0U && !aad) || (len > 0U && (!in || !out))) return false;

    uint8_t rk[240];
    aes256_key_expand(key, rk);

    uint8_t zero[16] = { 0 };
    uint8_t h[16]    = { 0 };
    aes256_encrypt_block(rk, zero, h);

    uint8_t j0[16];
    memcpy(j0, iv, 12U);
    j0[12] = 0U; j0[13] = 0U; j0[14] = 0U; j0[15] = 1U;

    uint8_t s0[16];
    aes256_encrypt_block(rk, j0, s0);

    // 若为解密，先对密文算 GHASH 并在明文写出前恒定时间校验 Tag！
    // On decrypt, authenticate AAD + ciphertext before exposing plaintext.
    uint8_t gh[16] = { 0 };
    if (aad && aad_len > 0U) {
        gcm_ghash_update(gh, h, aad, aad_len);
    }

    if (!encrypt) {
        if (len > 0U) {
            gcm_ghash_update(gh, h, in, len);
        }
        uint8_t len_blk[16];
        uint64_t aad_bits = (uint64_t)aad_len * 8ULL;
        uint64_t ct_bits  = (uint64_t)len * 8ULL;
        store_be32(len_blk + 0,  (uint32_t)(aad_bits >> 32));
        store_be32(len_blk + 4,  (uint32_t)(aad_bits & 0xFFFFFFFFULL));
        store_be32(len_blk + 8,  (uint32_t)(ct_bits >> 32));
        store_be32(len_blk + 12, (uint32_t)(ct_bits & 0xFFFFFFFFULL));
        gcm_ghash_update(gh, h, len_blk, 16U);

        uint8_t expected[16];
        for (int i = 0; i < 16; ++i) expected[i] = (uint8_t)(gh[i] ^ s0[i]);
        bool ok = ct_equal(expected, tag, 16U);
        secure_zero(expected, sizeof(expected));
        if (!ok) {
            if (out && len > 0U) secure_zero(out, len);
            secure_zero(rk, sizeof(rk));
            secure_zero(h, sizeof(h));
            secure_zero(s0, sizeof(s0));
            secure_zero(j0, sizeof(j0));
            secure_zero(gh, sizeof(gh));
            return false;
        }
    }

    // GCTR 加解密（计数器从 2 开始） / GCTR stream cipher starting from counter 2
    uint8_t ctr[16];
    uint8_t ks[16];
    memcpy(ctr, j0, 16U);
    uint32_t cnt = 1U;
    size_t off = 0;
    while (off < len) {
        cnt += 1U;
        store_be32(ctr + 12, cnt);
        aes256_encrypt_block(rk, ctr, ks);
        size_t chunk = (len - off >= 16U) ? 16U : (len - off);
        for (size_t i = 0; i < chunk; ++i) {
            out[off + i] = (uint8_t)(in[off + i] ^ ks[i]);
        }
        off += chunk;
    }
    secure_zero(ks, sizeof(ks));
    secure_zero(ctr, sizeof(ctr));

    if (encrypt) {
        if (len > 0U) {
            gcm_ghash_update(gh, h, out, len);
        }
        uint8_t len_blk[16];
        uint64_t aad_bits = (uint64_t)aad_len * 8ULL;
        uint64_t ct_bits  = (uint64_t)len * 8ULL;
        store_be32(len_blk + 0,  (uint32_t)(aad_bits >> 32));
        store_be32(len_blk + 4,  (uint32_t)(aad_bits & 0xFFFFFFFFULL));
        store_be32(len_blk + 8,  (uint32_t)(ct_bits >> 32));
        store_be32(len_blk + 12, (uint32_t)(ct_bits & 0xFFFFFFFFULL));
        gcm_ghash_update(gh, h, len_blk, 16U);
        for (int i = 0; i < 16; ++i) {
            tag[i] = (uint8_t)(gh[i] ^ s0[i]);
        }
    }

    secure_zero(rk, sizeof(rk));
    secure_zero(h, sizeof(h));
    secure_zero(s0, sizeof(s0));
    secure_zero(j0, sizeof(j0));
    secure_zero(gh, sizeof(gh));
    return true;
}

/* ---- 多 Wi-Fi 凭证管理与扫描匹配排序 / Multi-Wi-Fi Store & Scan Ranking ---- */

void pp_wifi_store_init(pp_wifi_store_t *store) {
    if (!store) return;
    secure_zero(store, sizeof(*store));
}

int pp_wifi_store_find(const pp_wifi_store_t *store, const char *ssid) {
    if (!store || !ssid || !ssid[0]) return -1;
    uint8_t n = store->count > PP_WIFI_MAX_SAVED ? PP_WIFI_MAX_SAVED : store->count;
    for (uint8_t i = 0; i < n; ++i) {
        if (strcmp(store->items[i].ssid, ssid) == 0) {
            return (int)i;
        }
    }
    return -1;
}

bool pp_wifi_store_upsert(pp_wifi_store_t *store, const char *ssid, const char *password) {
    if (!store || !ssid || !ssid[0]) return false;
    size_t slen = strlen(ssid);
    if (slen == 0U || slen > PP_WIFI_SSID_MAX_LEN) return false;
    const char *pwd = password ? password : "";
    size_t plen = strlen(pwd);
    if (plen > PP_WIFI_PWD_MAX_LEN) return false;

    store->next_seq += 1U;
    if (store->next_seq == 0U) store->next_seq = 1U;

    int idx = pp_wifi_store_find(store, ssid);
    if (idx < 0) {
        if (store->count < PP_WIFI_MAX_SAVED) {
            idx = (int)store->count++;
        } else {
            // 满额时淘汰 last_ok_seq 最小的项（LRU） / Evict lowest last_ok_seq (LRU) when full
            idx = 0;
            uint32_t min_seq = store->items[0].last_ok_seq;
            for (int i = 1; i < (int)PP_WIFI_MAX_SAVED; ++i) {
                if (store->items[i].last_ok_seq < min_seq) {
                    min_seq = store->items[i].last_ok_seq;
                    idx = i;
                }
            }
        }
    }

    secure_zero(&store->items[idx], sizeof(store->items[idx]));
    memcpy(store->items[idx].ssid, ssid, slen);
    if (plen > 0U) memcpy(store->items[idx].password, pwd, plen);
    store->items[idx].last_ok_seq = store->next_seq;
    return true;
}

bool pp_wifi_store_delete(pp_wifi_store_t *store, const char *ssid) {
    int idx = pp_wifi_store_find(store, ssid);
    if (idx < 0) return false;
    for (int i = idx; i + 1 < (int)store->count; ++i) {
        store->items[i] = store->items[i + 1];
    }
    store->count--;
    secure_zero(&store->items[store->count], sizeof(store->items[0]));
    return true;
}

void pp_wifi_store_mark_connected(pp_wifi_store_t *store, const char *ssid) {
    int idx = pp_wifi_store_find(store, ssid);
    if (idx < 0) return;
    store->next_seq += 1U;
    if (store->next_seq == 0U) store->next_seq = 1U;
    store->items[idx].last_ok_seq = store->next_seq;
}

int pp_wifi_dedup_scan_list(const pp_wifi_scan_ap_t *in_aps, int in_count,
                            pp_wifi_scan_ap_t *out_aps, int max_out) {
    if (!in_aps || !out_aps || in_count <= 0 || max_out <= 0) return 0;

    int out_n = 0;
    for (int i = 0; i < in_count; ++i) {
        if (!in_aps[i].ssid[0]) continue;
        int found = -1;
        for (int j = 0; j < out_n; ++j) {
            if (strcmp(out_aps[j].ssid, in_aps[i].ssid) == 0) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            if (in_aps[i].rssi > out_aps[found].rssi) {
                out_aps[found] = in_aps[i];
            }
        } else if (out_n < max_out) {
            out_aps[out_n++] = in_aps[i];
        } else {
            // 若输出数组已满，仅当新 AP 信号强于当前最弱项时替换。
            // When full, replace the weakest entry if the new AP has stronger RSSI.
            int weak = 0;
            for (int j = 1; j < out_n; ++j) {
                if (out_aps[j].rssi < out_aps[weak].rssi) weak = j;
            }
            if (in_aps[i].rssi > out_aps[weak].rssi) {
                out_aps[weak] = in_aps[i];
            }
        }
    }

    // 按信号强度降序排序 / Sort descending by RSSI
    for (int i = 0; i < out_n; ++i) {
        for (int j = i + 1; j < out_n; ++j) {
            if (out_aps[j].rssi > out_aps[i].rssi) {
                pp_wifi_scan_ap_t tmp = out_aps[i];
                out_aps[i] = out_aps[j];
                out_aps[j] = tmp;
            }
        }
    }
    return out_n;
}

int pp_wifi_match_and_rank(const pp_wifi_store_t *store,
                           const pp_wifi_scan_ap_t *scans, int scan_count,
                           pp_wifi_candidate_t *out_cands, int max_cands) {
    if (!store || !scans || !out_cands || store->count == 0U || scan_count <= 0 || max_cands <= 0) {
        return 0;
    }

    int n_saved = store->count > PP_WIFI_MAX_SAVED ? (int)PP_WIFI_MAX_SAVED : (int)store->count;
    // 先收集全部命中的已保存网络并按信号与活跃度完整排序，再截断前 max_cands 条，避免丢弃高信号候选。
    // Collect all matched saved networks, rank them completely by RSSI & recency, then truncate to max_cands.
    pp_wifi_candidate_t all_cands[PP_WIFI_MAX_SAVED];
    int all_n = 0;
    for (int ci = 0; ci < n_saved; ++ci) {
        if (!store->items[ci].ssid[0]) continue;
        int best_si = -1;
        for (int si = 0; si < scan_count; ++si) {
            if (!scans[si].ssid[0]) continue;
            if (strcmp(store->items[ci].ssid, scans[si].ssid) == 0) {
                if (best_si < 0 || scans[si].rssi > scans[best_si].rssi) {
                    best_si = si;
                }
            }
        }
        if (best_si >= 0) {
            all_cands[all_n].cred_index = ci;
            all_cands[all_n].scan_index = best_si;
            all_cands[all_n].rssi       = scans[best_si].rssi;
            all_cands[all_n].channel    = scans[best_si].channel;
            memcpy(all_cands[all_n].bssid, scans[best_si].bssid, 6U);
            all_n++;
        }
    }

    // 主键：RSSI 降序（信号最强优先）；次键：last_ok_seq 降序（最近成功/保存优先）。
    // Primary sort: strongest RSSI first; tie-breaker: most recently used/saved first.
    for (int i = 0; i < all_n; ++i) {
        for (int j = i + 1; j < all_n; ++j) {
            bool better = false;
            if (all_cands[j].rssi > all_cands[i].rssi) {
                better = true;
            } else if (all_cands[j].rssi == all_cands[i].rssi) {
                uint32_t seq_i = store->items[all_cands[i].cred_index].last_ok_seq;
                uint32_t seq_j = store->items[all_cands[j].cred_index].last_ok_seq;
                if (seq_j > seq_i) better = true;
            }
            if (better) {
                pp_wifi_candidate_t tmp = all_cands[i];
                all_cands[i] = all_cands[j];
                all_cands[j] = tmp;
            }
        }
    }

    int out_n = (all_n < max_cands) ? all_n : max_cands;
    for (int i = 0; i < out_n; ++i) {
        out_cands[i] = all_cands[i];
    }
    return out_n;
}

/* ---- 凭证序列化与硬件绑定 PPW1 密文保险库 / Serialization & PPW1 Vault ---- */

size_t pp_wifi_store_serialize(const pp_wifi_store_t *store, uint8_t *out_buf, size_t out_cap) {
    if (!store || !out_buf || out_cap < 5U) return 0U;
    uint8_t n = store->count > PP_WIFI_MAX_SAVED ? PP_WIFI_MAX_SAVED : store->count;
    size_t pos = 0U;
    out_buf[pos++] = n;
    store_le32(out_buf + pos, store->next_seq);
    pos += 4U;

    for (uint8_t i = 0; i < n; ++i) {
        size_t slen = strlen(store->items[i].ssid);
        size_t plen = strlen(store->items[i].password);
        if (slen == 0U || slen > PP_WIFI_SSID_MAX_LEN || plen > PP_WIFI_PWD_MAX_LEN) {
            return 0U;
        }
        if (pos + 1U + slen + 1U + plen + 4U > out_cap) {
            return 0U;
        }
        out_buf[pos++] = (uint8_t)slen;
        memcpy(out_buf + pos, store->items[i].ssid, slen);
        pos += slen;
        out_buf[pos++] = (uint8_t)plen;
        if (plen > 0U) {
            memcpy(out_buf + pos, store->items[i].password, plen);
            pos += plen;
        }
        store_le32(out_buf + pos, store->items[i].last_ok_seq);
        pos += 4U;
    }
    return pos;
}

bool pp_wifi_store_deserialize(const uint8_t *buf, size_t len, pp_wifi_store_t *out_store) {
    if (!buf || !out_store || len < 5U) return false;
    pp_wifi_store_t tmp;
    pp_wifi_store_init(&tmp);

    uint8_t n = buf[0];
    if (n > PP_WIFI_MAX_SAVED) goto fail;
    tmp.next_seq = load_le32(buf + 1);
    size_t pos = 5U;

    for (uint8_t i = 0; i < n; ++i) {
        if (pos + 2U > len) goto fail;
        uint8_t slen = buf[pos++];
        if (slen == 0U || slen > PP_WIFI_SSID_MAX_LEN || pos + slen + 1U > len) goto fail;
        memcpy(tmp.items[i].ssid, buf + pos, slen);
        tmp.items[i].ssid[slen] = '\0';
        pos += slen;

        uint8_t plen = buf[pos++];
        if (plen > PP_WIFI_PWD_MAX_LEN || pos + plen + 4U > len) goto fail;
        if (plen > 0U) {
            memcpy(tmp.items[i].password, buf + pos, plen);
        }
        tmp.items[i].password[plen] = '\0';
        pos += plen;

        tmp.items[i].last_ok_seq = load_le32(buf + pos);
        pos += 4U;
        tmp.count++;
    }
    if (pos != len) goto fail;

    *out_store = tmp;
    secure_zero(&tmp, sizeof(tmp));
    return true;

fail:
    secure_zero(&tmp, sizeof(tmp));
    return false;
}

static void hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *msg, size_t msg_len,
                        uint8_t out_mac[32]) {
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key_len > 64U) {
        pp_sha256(key, key_len, k_pad);
    } else if (key_len > 0U) {
        memcpy(k_pad, key, key_len);
    }

    uint8_t i_key[64], o_key[64];
    for (size_t i = 0; i < 64U; ++i) {
        i_key[i] = (uint8_t)(k_pad[i] ^ 0x36U);
        o_key[i] = (uint8_t)(k_pad[i] ^ 0x5CU);
    }

    uint8_t inner[32];
    pp_sha256_ctx_t ctx;
    pp_sha256_init(&ctx);
    pp_sha256_update(&ctx, i_key, 64U);
    if (msg && msg_len > 0U) pp_sha256_update(&ctx, msg, msg_len);
    pp_sha256_final(&ctx, inner);

    pp_sha256_init(&ctx);
    pp_sha256_update(&ctx, o_key, 64U);
    pp_sha256_update(&ctx, inner, 32U);
    pp_sha256_final(&ctx, out_mac);

    secure_zero(k_pad, sizeof(k_pad));
    secure_zero(i_key, sizeof(i_key));
    secure_zero(o_key, sizeof(o_key));
    secure_zero(inner, sizeof(inner));
}

// RFC 2898 PBKDF2-HMAC-SHA256 单块 32 字节密钥拉伸。
// RFC 2898 PBKDF2-HMAC-SHA256 single-block (32-byte) key stretching.
static void pbkdf2_hmac_sha256_32(const uint8_t *pass, size_t pass_len,
                                  const uint8_t *salt, size_t salt_len,
                                  uint32_t iterations, uint8_t out_dk[32]) {
    uint8_t u[32], t[32];
    uint8_t salt_blk[80];
    if (salt_len + 4U > sizeof(salt_blk)) salt_len = sizeof(salt_blk) - 4U;
    memcpy(salt_blk, salt, salt_len);
    store_be32(salt_blk + salt_len, 1U);

    hmac_sha256(pass, pass_len, salt_blk, salt_len + 4U, u);
    memcpy(t, u, 32U);
    for (uint32_t it = 1U; it < iterations; ++it) {
        hmac_sha256(pass, pass_len, u, 32U, u);
        for (size_t i = 0; i < 32U; ++i) t[i] ^= u[i];
    }
    memcpy(out_dk, t, 32U);
    secure_zero(u, sizeof(u));
    secure_zero(t, sizeof(t));
    secure_zero(salt_blk, sizeof(salt_blk));
}

static void derive_device_key_v1_legacy(const uint8_t hw_uid[6], uint8_t out_key[32]) {
    static const char k_prefix[] = "PicoPure-WiFiVault-v1";
    static const char k_suffix[] = "ReadPico-eFuse-Bind";
    uint8_t material[sizeof(k_prefix) + 6U + sizeof(k_suffix)];
    size_t pos = 0U;
    memcpy(material + pos, k_prefix, sizeof(k_prefix));
    pos += sizeof(k_prefix);
    memcpy(material + pos, hw_uid, 6U);
    pos += 6U;
    memcpy(material + pos, k_suffix, sizeof(k_suffix));
    pos += sizeof(k_suffix);
    pp_sha256(material, pos, out_key);
    secure_zero(material, sizeof(material));
}

static void derive_device_key_v2(const uint8_t hw_uid[6], const uint8_t nonce[12], uint8_t out_key[32]) {
    static const uint8_t k_dom[] = "PicoPure-WiFiVault-v2-ReadPico-eFuse";
    uint8_t salt[sizeof(k_dom) - 1U + PP_WIFI_VAULT_NONCE_LEN];
    memcpy(salt, k_dom, sizeof(k_dom) - 1U);
    memcpy(salt + sizeof(k_dom) - 1U, nonce, PP_WIFI_VAULT_NONCE_LEN);
    // 2048 轮 PBKDF2-HMAC-SHA256 拉伸并绑定每次随机 Nonce，大幅提高离线暴力破解门槛。
    // 2048-round PBKDF2-HMAC-SHA256 bound to per-vault nonce raises offline brute-force cost.
    pbkdf2_hmac_sha256_32(hw_uid, 6U, salt, sizeof(salt), 2048U, out_key);
    secure_zero(salt, sizeof(salt));
}

void pp_wifi_derive_device_key(const uint8_t hw_uid[6], uint8_t out_key[32]) {
    static const uint8_t k_salt[] = "PicoPure-WiFiVault-v2-ReadPico-eFuse-Bind";
    pbkdf2_hmac_sha256_32(hw_uid, 6U, k_salt, sizeof(k_salt) - 1U, 2048U, out_key);
}

size_t pp_wifi_vault_seal(const pp_wifi_store_t *store,
                          const uint8_t hw_uid[6],
                          const uint8_t nonce[12],
                          uint8_t *out_blob, size_t out_cap) {
    if (!store || !hw_uid || !nonce || !out_blob) return 0U;

    uint8_t plain[1200];
    size_t pt_len = pp_wifi_store_serialize(store, plain, sizeof(plain));
    if (pt_len == 0U) {
        secure_zero(plain, sizeof(plain));
        return 0U;
    }

    size_t total = PP_WIFI_VAULT_HDR_LEN + pt_len + PP_WIFI_VAULT_TAG_LEN;
    if (total > out_cap) {
        secure_zero(plain, sizeof(plain));
        return 0U;
    }

    // 头部：Magic "PPW1" (4B) + Version=2 (1B, PBKDF2-HMAC-SHA256) + Flags (1B) + Nonce (12B)
    // Header: Magic "PPW1" (4B) + Version=2 (1B, PBKDF2-HMAC-SHA256) + Flags (1B) + Nonce (12B)
    out_blob[0] = 'P';
    out_blob[1] = 'P';
    out_blob[2] = 'W';
    out_blob[3] = '1';
    out_blob[4] = 2U;
    out_blob[5] = 0U;
    memcpy(out_blob + 6U, nonce, PP_WIFI_VAULT_NONCE_LEN);

    uint8_t key[32];
    derive_device_key_v2(hw_uid, nonce, key);

    bool ok = pp_aes256_gcm_crypt(true, key, nonce,
                                  out_blob, PP_WIFI_VAULT_HDR_LEN,
                                  plain, pt_len,
                                  out_blob + PP_WIFI_VAULT_HDR_LEN,
                                  out_blob + PP_WIFI_VAULT_HDR_LEN + pt_len);
    secure_zero(key, sizeof(key));
    secure_zero(plain, sizeof(plain));
    return ok ? total : 0U;
}

bool pp_wifi_vault_open(const uint8_t *blob, size_t blob_len,
                        const uint8_t hw_uid[6],
                        pp_wifi_store_t *out_store) {
    if (!blob || !hw_uid || !out_store) return false;
    pp_wifi_store_init(out_store);

    if (blob_len < PP_WIFI_VAULT_HDR_LEN + 5U + PP_WIFI_VAULT_TAG_LEN ||
        blob_len > PP_WIFI_VAULT_MAX_BLOB) {
        return false;
    }
    if (blob[0] != 'P' || blob[1] != 'P' || blob[2] != 'W' || blob[3] != '1' ||
        (blob[4] != 1U && blob[4] != 2U)) {
        return false;
    }

    size_t pt_len = blob_len - PP_WIFI_VAULT_HDR_LEN - PP_WIFI_VAULT_TAG_LEN;
    uint8_t plain[1200];
    if (pt_len > sizeof(plain)) return false;

    uint8_t key[32];
    if (blob[4] == 2U) {
        derive_device_key_v2(hw_uid, blob + 6U, key);
    } else {
        // 兼容旧版 v1 加密文件，确保平滑升级无损读取。
        // Backward-compatible fallback for legacy v1 vaults during migration.
        derive_device_key_v1_legacy(hw_uid, key);
    }

    uint8_t tag[PP_WIFI_VAULT_TAG_LEN];
    memcpy(tag, blob + PP_WIFI_VAULT_HDR_LEN + pt_len, PP_WIFI_VAULT_TAG_LEN);

    bool ok = pp_aes256_gcm_crypt(false, key, blob + 6U,
                                  blob, PP_WIFI_VAULT_HDR_LEN,
                                  blob + PP_WIFI_VAULT_HDR_LEN, pt_len,
                                  plain, tag);
    secure_zero(key, sizeof(key));
    if (!ok) {
        secure_zero(plain, sizeof(plain));
        return false;
    }

    ok = pp_wifi_store_deserialize(plain, pt_len, out_store);
    secure_zero(plain, sizeof(plain));
    if (!ok) {
        pp_wifi_store_init(out_store);
    }
    return ok;
}

bool pp_wifi_vault_save_file(const char *path,
                             const pp_wifi_store_t *store,
                             const uint8_t hw_uid[6],
                             const uint8_t nonce[12]) {
    if (!path || !path[0] || !store || !hw_uid || !nonce) return false;

    uint8_t blob[PP_WIFI_VAULT_MAX_BLOB];
    size_t blen = pp_wifi_vault_seal(store, hw_uid, nonce, blob, sizeof(blob));
    if (blen == 0U) return false;

    char tmp_path[280];
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (wn <= 0 || (size_t)wn >= sizeof(tmp_path)) return false;

    FILE *f = fopen(tmp_path, "wb");
    if (!f) return false;
    size_t written = fwrite(blob, 1U, blen, f);
    bool wr_err = ferror(f) != 0;
    int ferr = fflush(f);
    int serr = (written == blen && !wr_err && ferr == 0) ? fsync(fileno(f)) : -1;
    int cerr = fclose(f);
    if (written != blen || wr_err || ferr != 0 || serr != 0 || cerr != 0) {
        (void)remove(tmp_path);
        return false;
    }
    // 优先直接原子覆盖 rename（POSIX/LittleFS 零窗口）；FATFS 若返回失败再退回 remove + rename。
    // Try direct atomic rename first (zero window on POSIX/LittleFS); fall back to remove+rename for FATFS.
    if (rename(tmp_path, path) == 0) {
        return true;
    }
    (void)remove(path);
    if (rename(tmp_path, path) != 0) {
        // rename 失败时不删掉唯一幸存的 .tmp 文件，读取路径可自动自愈恢复。
        // Keep the surviving .tmp file if rename fails so pp_wifi_vault_load_file can recover it.
        return false;
    }
    return true;
}

static bool load_vault_from_single_file(const char *path,
                                        const uint8_t hw_uid[6],
                                        pp_wifi_store_t *out_store) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    uint8_t blob[PP_WIFI_VAULT_MAX_BLOB];
    size_t n = fread(blob, 1U, sizeof(blob), f);
    int extra = fgetc(f);
    fclose(f);
    if (extra != EOF || n == 0U) return false;

    return pp_wifi_vault_open(blob, n, hw_uid, out_store);
}

bool pp_wifi_vault_load_file(const char *path,
                             const uint8_t hw_uid[6],
                             pp_wifi_store_t *out_store) {
    if (!path || !path[0] || !hw_uid || !out_store) return false;
    pp_wifi_store_init(out_store);

    if (load_vault_from_single_file(path, hw_uid, out_store)) {
        return true;
    }

    // 掉电自愈：若主文件缺失或验签失败，尝试从残留的 .tmp 恢复并提升回主路径。
    // Crash recovery: if primary vault is missing or fails GCM auth, recover from orphaned .tmp and promote it.
    char tmp_path[280];
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (wn > 0 && (size_t)wn < sizeof(tmp_path) &&
        load_vault_from_single_file(tmp_path, hw_uid, out_store)) {
        if (rename(tmp_path, path) != 0) {
            (void)remove(path);
            (void)rename(tmp_path, path);
        }
        return true;
    }
    pp_wifi_store_init(out_store);
    return false;
}
