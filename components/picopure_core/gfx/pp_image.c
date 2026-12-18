/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：四阶段页面插图头部预探、JPEG/PNG/GIF/BMP 有界解码、S 曲线增强与误差扩散抖动实现。
 *
 * English: Implementation of 256B image header probing, bounded PSRAM decoding
 * (tjpgd 1/1..1/8 DCT scaling + stb_image progressive/PNG/GIF/BMP fallback),
 * S-curve contrast stretch, and Floyd-Steinberg / Atkinson dithering.
 *
 * 冻结：解码总内存严格受限于 PSRAM Arena；RGBA 透明通道必须与纯白纸底 (255) 预乘融合。
 * Frozen: Bound all decoder memory strictly within PSRAM; premultiply RGBA alpha against pure white (255).
 */

#include "pp_image.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "miniz.h"
#endif

#include "../vendor/tjpgd.h"

// 紧贴 8MB PSRAM 弹性余量上限（4 MB，兼顾 BMP/PNG 转换峰值），防超大 PNG 溢出回退到片上 SRAM。
// Bound stb_image heap to 4 MB (covers transient format conversion) to stay inside 8 MB PSRAM headroom.
#define PP_STBI_HEAP_LIMIT (4U * 1024U * 1024U)
#define PP_TJPGD_MAX_DIM   8192U
#define PP_TJPGD_MAX_PX    32000000ULL
static size_t s_stbi_used = 0;

typedef union {
    size_t      sz;
    max_align_t align;
} img_hdr_t;

static void *pp_stbi_malloc(size_t n) {
    if (s_stbi_used + sizeof(img_hdr_t) >= PP_STBI_HEAP_LIMIT ||
        n > PP_STBI_HEAP_LIMIT - s_stbi_used - sizeof(img_hdr_t)) {
        return NULL;
    }
    img_hdr_t *h = (img_hdr_t *)hal_psram_alloc(sizeof(img_hdr_t) + n);
    if (!h) return NULL;
    h->sz = n;
    s_stbi_used += n + sizeof(img_hdr_t);
    return (void *)(h + 1);
}

static void pp_stbi_free(void *p) {
    if (!p) return;
    img_hdr_t *h = ((img_hdr_t *)p) - 1;
    if (s_stbi_used >= h->sz + sizeof(img_hdr_t)) {
        s_stbi_used -= h->sz + sizeof(img_hdr_t);
    } else {
        s_stbi_used = 0;
    }
    hal_psram_free(h);
}

static void *pp_stbi_realloc(void *p, size_t n) {
    if (!p) return pp_stbi_malloc(n);
    img_hdr_t *old = ((img_hdr_t *)p) - 1;
    void *nw = pp_stbi_malloc(n);
    if (!nw) return NULL;
    memcpy(nw, p, old->sz < n ? old->sz : n);
    pp_stbi_free(p);
    return nw;
}

#define STBI_MALLOC(sz)       pp_stbi_malloc(sz)
#define STBI_REALLOC(p, newsz) pp_stbi_realloc(p, newsz)
#define STBI_FREE(p)          pp_stbi_free(p)
#define STBI_NO_STDIO
// 禁用 stb_image 内置 GIF 解码器：stbi__gif_load 在栈上分配约 35KB stbi__gif 结构体，
// -O2 下内联进 stbi__load_main 会立即撑爆 ESP32-S3 的 32KB 主任务栈导致解码任意 PNG/渐进 JPEG 即刻重启！
// Disable stb_image GIF decoder: stbi__gif_load allocates a ~35KB stbi__gif struct on stack which
// inlines into stbi__load_main under -O2 and overflows ESP32-S3's 32KB main stack on ANY PNG/JPEG!
#define STBI_NO_GIF
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_MAX_DIMENSIONS   4096
#define STB_IMAGE_IMPLEMENTATION
#include "../vendor/stb_image.h"

static uint8_t *s_img_arena = NULL;
static size_t   s_img_cap   = 0;

void pp_image_bind_arena(uint8_t *arena, size_t cap) {
    s_img_arena = arena;
    s_img_cap   = cap;
}

/* ---- 第一阶段：256 字节零解码头部尺寸预探 / Stage 1: 256-Byte Header Probe ---- */

bool pp_image_probe_header(const uint8_t *hdr, size_t len, uint16_t *out_w, uint16_t *out_h) {
    if (!hdr || len < 16 || !out_w || !out_h) return false;

    // 1. PNG: 89 50 4E 47 0D 0A 1A 0A + IHDR
    if (len >= 24 && memcmp(hdr, "\x89PNG\r\n\x1a\n", 8) == 0 && memcmp(hdr + 12, "IHDR", 4) == 0) {
        uint32_t w = ((uint32_t)hdr[16] << 24) | ((uint32_t)hdr[17] << 16) | ((uint32_t)hdr[18] << 8) | hdr[19];
        uint32_t h = ((uint32_t)hdr[20] << 24) | ((uint32_t)hdr[21] << 16) | ((uint32_t)hdr[22] << 8) | hdr[23];
        if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
        *out_w = (uint16_t)w;
        *out_h = (uint16_t)h;
        return true;
    }

    // 2. GIF87a / GIF89a
    if (memcmp(hdr, "GIF87a", 6) == 0 || memcmp(hdr, "GIF89a", 6) == 0) {
        uint16_t w = (uint16_t)(hdr[6] | (hdr[7] << 8));
        uint16_t h = (uint16_t)(hdr[8] | (hdr[9] << 8));
        if (w == 0 || h == 0) return false;
        *out_w = w;
        *out_h = h;
        return true;
    }

    // 3. BMP: "BM"
    if (len >= 26 && hdr[0] == 'B' && hdr[1] == 'M') {
        int32_t w = (int32_t)((uint32_t)hdr[18] | ((uint32_t)hdr[19] << 8) |
                              ((uint32_t)hdr[20] << 16) | ((uint32_t)hdr[21] << 24));
        int32_t h = (int32_t)((uint32_t)hdr[22] | ((uint32_t)hdr[23] << 8) |
                              ((uint32_t)hdr[24] << 16) | ((uint32_t)hdr[25] << 24));
        int64_t abs_h = (h < 0) ? -(int64_t)h : (int64_t)h;
        if (w <= 0 || abs_h <= 0 || w > 16384 || abs_h > 16384) return false;
        *out_w = (uint16_t)w;
        *out_h = (uint16_t)abs_h;
        return true;
    }

    // 4. JPEG: FF D8 ... SOF0/SOF1/SOF2 (FF C0..C3, C5..C7, C9..CB, CD..CF)
    if (hdr[0] == 0xFFU && hdr[1] == 0xD8U) {
        size_t pos = 2;
        while (pos + 9 <= len) {
            while (pos < len && hdr[pos] != 0xFFU) pos++;
            while (pos < len && hdr[pos] == 0xFFU) pos++;
            if (pos >= len) break;
            uint8_t marker = hdr[pos++];
            if (marker == 0xD9U || marker == 0xDAU) break;
            if (marker == 0x00U || (marker >= 0xD0U && marker <= 0xD7U)) continue;
            if (pos + 2 > len) break;
            uint16_t seg_len = (uint16_t)((hdr[pos] << 8) | hdr[pos + 1]);
            if (seg_len < 2) break;
            if ((marker >= 0xC0U && marker <= 0xC3U) ||
                (marker >= 0xC5U && marker <= 0xC7U) ||
                (marker >= 0xC9U && marker <= 0xCBU) ||
                (marker >= 0xCDU && marker <= 0xCFU)) {
                if (pos + 7 <= len) {
                    uint16_t h = (uint16_t)((hdr[pos + 3] << 8) | hdr[pos + 4]);
                    uint16_t w = (uint16_t)((hdr[pos + 5] << 8) | hdr[pos + 6]);
                    if (w > 0 && h > 0) {
                        *out_w = w;
                        *out_h = h;
                        return true;
                    }
                }
                break;
            }
            pos += seg_len;
        }
    }
    return false;
}

/* ---- 第三阶段：基线 JPEG DCT 1/1..1/8 下采样 + 通用回退解码 ---- */
/* ---- Stage 3: tjpgd DCT Ratio Downsample + stb_image Fallback ---- */

typedef struct {
    const uint8_t *src;
    size_t         len;
    size_t         pos;
    uint8_t       *gray_dst;
    uint16_t       dst_w;
    uint16_t       dst_h;
    uint16_t       crop_x;
    uint16_t       crop_y;
    uint16_t       crop_w;
    uint16_t       crop_h;
} tjpgd_ctx_t;

static size_t tjpgd_in_func(JDEC *jd, uint8_t *buff, size_t nbyte) {
    tjpgd_ctx_t *ctx = (tjpgd_ctx_t *)jd->device;
    size_t rem = ctx->len - ctx->pos;
    if (nbyte > rem) nbyte = rem;
    if (buff && nbyte > 0) memcpy(buff, ctx->src + ctx->pos, nbyte);
    ctx->pos += nbyte;
    return nbyte;
}

static int tjpgd_out_func(JDEC *jd, void *bitmap, JRECT *rect) {
    tjpgd_ctx_t *ctx = (tjpgd_ctx_t *)jd->device;
#if JD_FORMAT == 2
    const uint8_t *yplane = (const uint8_t *)bitmap;
#else
    const uint8_t *rgb = (const uint8_t *)bitmap;
#endif
    const int bw = (int)(rect->right - rect->left + 1);
    const int bh = (int)(rect->bottom - rect->top + 1);

    int rx0 = (int)rect->left;
    int rx1 = (int)rect->right + 1;
    int ry0 = (int)rect->top;
    int ry1 = (int)rect->bottom + 1;
    if (rx0 < (int)ctx->crop_x) rx0 = (int)ctx->crop_x;
    if (ry0 < (int)ctx->crop_y) ry0 = (int)ctx->crop_y;
    if (rx1 > (int)(ctx->crop_x + ctx->crop_w)) rx1 = (int)(ctx->crop_x + ctx->crop_w);
    if (ry1 > (int)(ctx->crop_y + ctx->crop_h)) ry1 = (int)(ctx->crop_y + ctx->crop_h);
    if (rx0 >= rx1 || ry0 >= ry1) return 1;

    if (ctx->dst_w == 0 || ctx->dst_h == 0 || ctx->crop_w == 0 || ctx->crop_h == 0) return 1;

    // 双端向上取整形成严格互不重叠的半开区间 [dy0, dy1) / [dx0, dx1)，消除非整数缩放 1px MCU 接缝。
    // Ceil both bounds to form disjoint half-open intervals [dy0, dy1) / [dx0, dx1), eliminating 1px MCU seams.
    int dy0 = (int)((((uint64_t)(ry0 - (int)ctx->crop_y) * (uint64_t)ctx->dst_h) + ctx->crop_h - 1U) / ctx->crop_h);
    int dy1 = (int)((((uint64_t)(ry1 - (int)ctx->crop_y) * (uint64_t)ctx->dst_h) + ctx->crop_h - 1U) / ctx->crop_h);
    int dx0 = (int)((((uint64_t)(rx0 - (int)ctx->crop_x) * (uint64_t)ctx->dst_w) + ctx->crop_w - 1U) / ctx->crop_w);
    int dx1 = (int)((((uint64_t)(rx1 - (int)ctx->crop_x) * (uint64_t)ctx->dst_w) + ctx->crop_w - 1U) / ctx->crop_w);
    if (dy1 > ctx->dst_h) dy1 = ctx->dst_h;
    if (dx1 > ctx->dst_w) dx1 = ctx->dst_w;
    if (dy0 >= dy1 || dx0 >= dx1) return 1;

    // 使用 64 位中间算术构造 16.16 定点步进，直读 JD_FORMAT=2 原生 Y 灰度平面。
    // Compute 16.16 fixed-point stepping via 64-bit math directly from native JD_FORMAT=2 Y plane.
    const uint32_t step_x = (uint32_t)(((uint64_t)ctx->crop_w << 16) / ctx->dst_w);
    const uint32_t x_init = (uint32_t)((((uint64_t)dx0 * (uint64_t)ctx->crop_w) << 16) / ctx->dst_w);

    for (int dy = dy0; dy < dy1; ++dy) {
        int sy = (int)ctx->crop_y + (int)(((uint64_t)dy * (uint64_t)ctx->crop_h) / ctx->dst_h) - (int)rect->top;
        if (sy < 0) sy = 0;
        if (sy >= bh) sy = bh - 1;
#if JD_FORMAT == 2
        const uint8_t *srow = &yplane[(size_t)sy * (size_t)bw];
#else
        const uint8_t *srow = &rgb[(size_t)sy * (size_t)bw * 3U];
#endif
        uint8_t       *drow = &ctx->gray_dst[(size_t)dy * ctx->dst_w];
        uint32_t sx_fp = x_init;
        for (int dx = dx0; dx < dx1; ++dx) {
            int sx = (int)ctx->crop_x + (int)(sx_fp >> 16) - (int)rect->left;
            sx_fp += step_x;
            if (sx < 0) sx = 0;
            if (sx >= bw) sx = bw - 1;
#if JD_FORMAT == 2
            drow[dx] = srow[sx];
#else
            const uint8_t *p = &srow[(size_t)sx * 3U];
            drow[dx] = (uint8_t)((77U * p[0] + 150U * p[1] + 29U * p[2]) >> 8);
#endif
        }
    }
    return 1;
}

static void compute_aspect_cover_crop(uint16_t src_w, uint16_t src_h,
                                      uint16_t dst_w, uint16_t dst_h,
                                      uint16_t *out_cx, uint16_t *out_cy,
                                      uint16_t *out_cw, uint16_t *out_ch) {
    if ((uint64_t)src_w * (uint64_t)dst_h >= (uint64_t)src_h * (uint64_t)dst_w) {
        uint32_t cw = (uint32_t)(((uint64_t)src_h * (uint64_t)dst_w) / dst_h);
        if (cw < 1U) cw = 1U;
        if (cw > src_w) cw = src_w;
        *out_cx = (uint16_t)((src_w - cw) / 2U);
        *out_cy = 0;
        *out_cw = (uint16_t)cw;
        *out_ch = src_h;
    } else {
        uint32_t ch = (uint32_t)(((uint64_t)src_w * (uint64_t)dst_h) / dst_w);
        if (ch < 1U) ch = 1U;
        if (ch > src_h) ch = src_h;
        *out_cx = 0;
        *out_cy = (uint16_t)((src_h - ch) / 2U);
        *out_cw = src_w;
        *out_ch = (uint16_t)ch;
    }
}

static void compute_aspect_fit(uint16_t src_w, uint16_t src_h,
                               uint16_t max_w, uint16_t max_h,
                               uint16_t *out_w, uint16_t *out_h) {
    uint32_t dw = src_w, dh = src_h;
    if (dw > max_w) {
        dh = (dh * max_w + dw / 2) / dw;
        dw = max_w;
    }
    if (dh > max_h) {
        dw = (dw * max_h + dh / 2) / dh;
        dh = max_h;
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    *out_w = (uint16_t)dw;
    *out_h = (uint16_t)dh;
}

// 墨水屏直方图端值拉伸 + S 型对比度曲线增强，拉开中灰暗部细节。
// Histogram endpoint stretch + S-curve contrast LUT tailored for narrow-DR E-Ink panels.
static void enhance_eink_contrast(uint8_t *gray, size_t count) {
    if (!gray || count < 16) return;
    // 1KB 直方图直接驻留片上栈，避免 PSRAM 分配与高频随机写失配。
    // Keep 1KB histogram on internal stack to avoid PSRAM allocation and cache misses.
    uint32_t hist[256];
    memset(hist, 0, sizeof(hist));
    for (size_t i = 0; i < count; ++i) hist[gray[i]]++;

    uint32_t cut = (uint32_t)(count / 100U); // 1% percentile clip
    uint32_t acc = 0;
    int lo = 0, hi = 255;
    for (int i = 0; i < 256; ++i) {
        acc += hist[i];
        if (acc > cut) { lo = i; break; }
    }
    acc = 0;
    for (int i = 255; i >= 0; --i) {
        acc += hist[i];
        if (acc > cut) { hi = i; break; }
    }
    if (hi - lo < 40) { lo = 0; hi = 255; }

    uint8_t lut[256];
    for (int i = 0; i < 256; ++i) {
        int v = (i <= lo) ? 0 : (i >= hi) ? 255 : ((i - lo) * 255) / (hi - lo);
        // Smooth cubic S-curve: 3t^2 - 2t^3 blended 40% with linear t
        int t2 = (v * v + 127) / 255;
        int t3 = (t2 * v + 127) / 255;
        int scurve = 3 * t2 - 2 * t3;
        if (scurve < 0) scurve = 0;
        if (scurve > 255) scurve = 255;
        lut[i] = (uint8_t)((v * 3 + scurve * 2 + 2) / 5);
    }
    for (size_t i = 0; i < count; ++i) {
        gray[i] = lut[gray[i]];
    }
}

#define DITHER_STATIC_MAX_W 1280U
static int16_t s_dither_err_static[3U * (DITHER_STATIC_MAX_W + 4U)];

// 误差扩散抖动量化为 4bpp：
// - binary_halftone_only == true : Atkinson 1-bit 超清网点（仅输出 0x0 与 0xF，适配 DU 极速刷屏）
// - binary_halftone_only == false: Floyd-Steinberg 4-bit 16 灰阶细腻抖动（自动触发 GC16）
static void dither_gray8_to_4bpp(const uint8_t *gray, uint16_t w, uint16_t h,
                                 bool binary_only, uint8_t *out_4bpp) {
    const uint16_t stride = (uint16_t)((w + 1U) / 2U);
    const int rw = (int)w + 4;
    const size_t err_bytes = (size_t)rw * 3U * sizeof(int16_t);

    bool heap_err = false;
    int16_t *err_rows = NULL;
    if (w <= DITHER_STATIC_MAX_W) {
        err_rows = s_dither_err_static;
        memset(err_rows, 0, err_bytes);
    } else {
        err_rows = (int16_t *)hal_psram_alloc(err_bytes);
        heap_err = (err_rows != NULL);
    }

    if (!err_rows) {
        for (uint16_t y = 0; y < h; ++y) {
            const uint8_t *grow = &gray[(size_t)y * w];
            uint8_t       *prow = &out_4bpp[(size_t)y * stride];
            for (uint16_t x = 0; x < w; x += 2) {
                uint8_t v0 = grow[x];
                uint8_t g0 = binary_only ? (v0 < 128 ? 0x0U : 0xFU) : (uint8_t)(v0 >> 4);
                uint8_t g1 = PP_GRAY_WHITE;
                if (x + 1U < w) {
                    uint8_t v1 = grow[x + 1U];
                    g1 = binary_only ? (v1 < 128 ? 0x0U : 0xFU) : (uint8_t)(v1 >> 4);
                }
                prow[x >> 1] = (uint8_t)((g0 << 4) | g1);
            }
        }
        return;
    }

    uint8_t quant_lut[256];
    if (!binary_only) {
        for (int i = 0; i < 256; ++i) {
            quant_lut[i] = (uint8_t)((i * 15 + 127) / 255);
        }
    }

    int16_t *r0 = err_rows;
    int16_t *r1 = err_rows + rw;
    int16_t *r2 = err_rows + rw * 2;

    for (uint16_t y = 0; y < h; ++y) {
        const uint8_t *grow = &gray[(size_t)y * w];
        uint8_t       *prow = &out_4bpp[(size_t)y * stride];
        uint8_t hi_nib = 0xFU;
        for (uint16_t x = 0; x < w; ++x) {
            int val = (int)grow[x] + r0[x + 2];
            if (val < 0) val = 0;
            else if (val > 255) val = 255;

            uint8_t g4;
            int err;
            if (binary_only) {
                if (val < 128) {
                    g4  = PP_GRAY_BLACK;
                    err = val;
                } else {
                    g4  = PP_GRAY_WHITE;
                    err = val - 255;
                }
                int e8 = err >> 3;
                r0[x + 3] += (int16_t)e8;
                r0[x + 4] += (int16_t)e8;
                r1[x + 1] += (int16_t)e8;
                r1[x + 2] += (int16_t)e8;
                r1[x + 3] += (int16_t)e8;
                r2[x + 2] += (int16_t)e8;
            } else {
                g4  = quant_lut[val];
                err = val - ((int)g4 * 17);
                r0[x + 3] += (int16_t)((err * 7) >> 4);
                r1[x + 1] += (int16_t)((err * 3) >> 4);
                r1[x + 2] += (int16_t)((err * 5) >> 4);
                r1[x + 3] += (int16_t)((err * 1) >> 4);
            }

            if ((x & 1U) == 0U) {
                hi_nib = g4;
            } else {
                prow[x >> 1] = (uint8_t)((hi_nib << 4) | g4);
            }
        }
        if ((w & 1U) != 0U) {
            prow[w >> 1] = (uint8_t)((hi_nib << 4) | PP_GRAY_WHITE);
        }
        int16_t *tmp = r0;
        r0 = r1;
        r1 = r2;
        r2 = tmp;
        memset(r2, 0, (size_t)rw * sizeof(int16_t));
    }
    if (heap_err) {
        hal_psram_free(err_rows);
    }
}

static void clamp_fit_arena(uint16_t *io_w, uint16_t *io_h, size_t cap_4bpp) {
    if (!io_w || !io_h || cap_4bpp < 64) return;
    while (*io_w > 8 || *io_h > 8) {
        size_t stride = ((size_t)(*io_w) + 1U) / 2U;
        if (stride * (size_t)(*io_h) <= cap_4bpp) break;
        // 按比例微缩至安全落入 4bpp 静态池，绝不因 2x 放大或极端宽高比而解码失败。
        // Proportionally scale down so even extreme aspect ratios always fit inside the static 4bpp arena.
        uint32_t nw = (*io_w > 8) ? (((uint32_t)(*io_w) * 9U) / 10U) : *io_w;
        uint32_t nh = (*io_h > 8) ? (((uint32_t)(*io_h) * 9U) / 10U) : *io_h;
        if (*io_w > 8 && nw >= *io_w) nw = *io_w - 1U;
        if (*io_h > 8 && nh >= *io_h) nh = *io_h - 1U;
        *io_w = (uint16_t)(nw < 8 && *io_w >= 8 ? 8 : (nw < 1 ? 1 : nw));
        *io_h = (uint16_t)(nh < 8 && *io_h >= 8 ? 8 : (nh < 1 ? 1 : nh));
    }
}

/* ---- 零全帧灰度缓冲流式抖动器与磁盘流式解码管线 ---- */
/* ---- Zero-Full-Frame Streaming Ditherer & Disk Streaming Decoders ---- */

static uint8_t s_scurve_lut[256];
static bool    s_scurve_lut_ready = false;

static void ensure_scurve_lut(void) {
    if (s_scurve_lut_ready) return;
    for (int i = 0; i < 256; ++i) {
        int t2 = (i * i + 127) / 255;
        int t3 = (t2 * i + 127) / 255;
        int scurve = 3 * t2 - 2 * t3;
        if (scurve < 0) scurve = 0;
        if (scurve > 255) scurve = 255;
        s_scurve_lut[i] = (uint8_t)((i * 3 + scurve * 2 + 2) / 5);
    }
    s_scurve_lut_ready = true;
}

static inline uint8_t blend_gray_alpha_white(uint32_t gray, uint32_t alpha) {
    if (alpha >= 255U) return (uint8_t)gray;
    if (alpha == 0U) return 255U;
    uint32_t v = gray * alpha + 255U * (255U - alpha) + 128U;
    return (uint8_t)((v + (v >> 8)) >> 8);
}

typedef struct {
    uint16_t w;
    uint16_t h;
    uint16_t stride;
    uint16_t cur_y;
    int      rw;
    bool     binary_only;
    bool     heap_err;
    uint8_t *out_4bpp;
    int16_t *err_rows;
    int16_t *r0;
    int16_t *r1;
    int16_t *r2;
    uint8_t  quant_lut[256];
} stream_dither_t;

static void stream_dither_init(stream_dither_t *sd, uint16_t w, uint16_t h,
                               bool binary_only, uint8_t *out_4bpp) {
    memset(sd, 0, sizeof(*sd));
    ensure_scurve_lut();
    sd->w           = w;
    sd->h           = h;
    sd->stride      = (uint16_t)((w + 1U) / 2U);
    sd->cur_y       = 0;
    sd->rw          = (int)w + 4;
    sd->binary_only = binary_only;
    sd->out_4bpp    = out_4bpp;

    const size_t err_bytes = (size_t)sd->rw * 3U * sizeof(int16_t);
    if (w <= DITHER_STATIC_MAX_W) {
        sd->err_rows = s_dither_err_static;
        memset(sd->err_rows, 0, err_bytes);
    } else {
        sd->err_rows = (int16_t *)hal_psram_alloc(err_bytes);
        sd->heap_err = (sd->err_rows != NULL);
    }
    if (sd->err_rows) {
        sd->r0 = sd->err_rows;
        sd->r1 = sd->err_rows + sd->rw;
        sd->r2 = sd->err_rows + sd->rw * 2;
    }
    if (!binary_only) {
        for (int i = 0; i < 256; ++i) {
            sd->quant_lut[i] = (uint8_t)((i * 15 + 127) / 255);
        }
    }
}

static void stream_dither_push_row(stream_dither_t *sd, const uint8_t *row_gray) {
    if (!sd || !row_gray || sd->cur_y >= sd->h) return;
    uint8_t *prow = &sd->out_4bpp[(size_t)sd->cur_y * sd->stride];
    const uint16_t w = sd->w;
    if (!sd->err_rows) {
        for (uint16_t x = 0; x < w; x += 2) {
            uint8_t v0 = s_scurve_lut[row_gray[x]];
            uint8_t g0 = sd->binary_only ? (v0 < 128 ? 0x0U : 0xFU) : (uint8_t)(v0 >> 4);
            uint8_t g1 = PP_GRAY_WHITE;
            if (x + 1U < w) {
                uint8_t v1 = s_scurve_lut[row_gray[x + 1U]];
                g1 = sd->binary_only ? (v1 < 128 ? 0x0U : 0xFU) : (uint8_t)(v1 >> 4);
            }
            prow[x >> 1] = (uint8_t)((g0 << 4) | g1);
        }
        sd->cur_y++;
        return;
    }

    int16_t *r0 = sd->r0;
    int16_t *r1 = sd->r1;
    int16_t *r2 = sd->r2;
    uint8_t hi_nib = PP_GRAY_WHITE;
    for (uint16_t x = 0; x < w; ++x) {
        int val = (int)s_scurve_lut[row_gray[x]] + r0[x + 2];
        if (val < 0) val = 0;
        else if (val > 255) val = 255;

        uint8_t g4;
        int err;
        if (sd->binary_only) {
            if (val < 128) {
                g4  = PP_GRAY_BLACK;
                err = val;
            } else {
                g4  = PP_GRAY_WHITE;
                err = val - 255;
            }
            int e8 = err >> 3;
            r0[x + 3] += (int16_t)e8;
            r0[x + 4] += (int16_t)e8;
            r1[x + 1] += (int16_t)e8;
            r1[x + 2] += (int16_t)e8;
            r1[x + 3] += (int16_t)e8;
            r2[x + 2] += (int16_t)e8;
        } else {
            g4  = sd->quant_lut[val];
            err = val - ((int)g4 * 17);
            r0[x + 3] += (int16_t)((err * 7) >> 4);
            r1[x + 1] += (int16_t)((err * 3) >> 4);
            r1[x + 2] += (int16_t)((err * 5) >> 4);
            r1[x + 3] += (int16_t)((err * 1) >> 4);
        }
        if ((x & 1U) == 0U) {
            hi_nib = g4;
        } else {
            prow[x >> 1] = (uint8_t)((hi_nib << 4) | g4);
        }
    }
    if ((w & 1U) != 0U) {
        prow[w >> 1] = (uint8_t)((hi_nib << 4) | PP_GRAY_WHITE);
    }
    int16_t *tmp = sd->r0;
    sd->r0 = sd->r1;
    sd->r1 = sd->r2;
    sd->r2 = tmp;
    memset(sd->r2, 0, (size_t)sd->rw * sizeof(int16_t));
    sd->cur_y++;
}

static void stream_dither_finish(stream_dither_t *sd) {
    if (!sd) return;
    while (sd->cur_y < sd->h) {
        memset(&sd->out_4bpp[(size_t)sd->cur_y * sd->stride], 0xFF, sd->stride);
        sd->cur_y++;
    }
    if (sd->heap_err && sd->err_rows) {
        hal_psram_free(sd->err_rows);
    }
    sd->err_rows = NULL;
    sd->heap_err = false;
}

// 支持有界文件切片 [base_off, slice_end) 或整文件缓冲流读（供 EPUB/CBZ 无压缩图片零拷贝直解）。
// Bounded file-slice buffered reader [base_off, slice_end) for zero-copy streaming from files or ZIP entries.
typedef struct {
    FILE    *f;
    uint8_t *buf;
    size_t   cap;
    size_t   pos;
    size_t   len;
    uint64_t base_off;
    uint64_t slice_end;
    uint64_t file_pos;
    bool     eof;
} file_stream_t;

static void file_stream_init(file_stream_t *fs, FILE *f, uint8_t *buf, size_t cap,
                             uint64_t base_off, uint64_t slice_len) {
    memset(fs, 0, sizeof(*fs));
    fs->f         = f;
    fs->buf       = buf;
    fs->cap       = cap;
    fs->base_off  = base_off;
    fs->slice_end = base_off + slice_len;
    fs->file_pos  = base_off;
    if (f && base_off <= (uint64_t)LONG_MAX) {
        if (fseek(f, (long)base_off, SEEK_SET) != 0) {
            fs->eof = true;
        }
    } else {
        fs->eof = true;
    }
}

static size_t file_stream_read(file_stream_t *fs, uint8_t *dst, size_t nbyte) {
    if (!fs || !fs->f || nbyte == 0U) return 0U;
    size_t done = 0U;
    while (done < nbyte) {
        size_t avail = fs->len - fs->pos;
        if (avail > 0U) {
            size_t take = (nbyte - done < avail) ? (nbyte - done) : avail;
            if (dst) memcpy(dst + done, fs->buf + fs->pos, take);
            fs->pos += take;
            done += take;
            continue;
        }
        if (fs->file_pos >= fs->slice_end) {
            fs->eof = true;
            break;
        }
        uint64_t slice_rem = fs->slice_end - fs->file_pos;
        size_t rem = nbyte - done;
        if ((uint64_t)rem > slice_rem) rem = (size_t)slice_rem;
        if (!dst && rem >= fs->cap) {
            uint64_t next_pos = fs->file_pos + (uint64_t)rem;
            if (next_pos <= (uint64_t)LONG_MAX && fseek(fs->f, (long)next_pos, SEEK_SET) == 0) {
                fs->file_pos = next_pos;
                done += rem;
                if (fs->file_pos >= fs->slice_end) fs->eof = true;
                break;
            }
        }
        size_t to_rd = ((uint64_t)fs->cap < slice_rem) ? fs->cap : (size_t)slice_rem;
        fs->pos = 0U;
        fs->len = fread(fs->buf, 1, to_rd, fs->f);
        fs->file_pos += (uint64_t)fs->len;
        if (fs->len == 0U) {
            fs->eof = true;
            break;
        }
    }
    return done;
}

static int stbi_fs_read(void *user, char *data, int size) {
    if (size <= 0) return 0;
    return (int)file_stream_read((file_stream_t *)user, (uint8_t *)data, (size_t)size);
}

static void stbi_fs_skip(void *user, int n) {
    file_stream_t *fs = (file_stream_t *)user;
    if (!fs || !fs->f || n == 0) return;
    if (n > 0) {
        (void)file_stream_read(fs, NULL, (size_t)n);
    } else {
        uint64_t logical_pos = fs->file_pos - (uint64_t)(fs->len - fs->pos);
        uint64_t step_back   = (uint64_t)(-(int64_t)n);
        uint64_t target      = (logical_pos > fs->base_off + step_back)
            ? (logical_pos - step_back)
            : fs->base_off;
        fs->pos      = 0U;
        fs->len      = 0U;
        fs->eof      = false;
        fs->file_pos = target;
        if (target <= (uint64_t)LONG_MAX) {
            (void)fseek(fs->f, (long)target, SEEK_SET);
        }
    }
}

static int stbi_fs_eof(void *user) {
    file_stream_t *fs = (file_stream_t *)user;
    if (!fs || !fs->f) return 1;
    if (fs->pos < fs->len) return 0;
    return (fs->eof || fs->file_pos >= fs->slice_end || feof(fs->f)) ? 1 : 0;
}

// 原始 ZIP DEFLATE 流式解压读取器：ESP32-S3 使用 ROM tinfl 32KB 环形窗口 + 4KB 读缓冲（共 ~47KB PSRAM），
// 实现 >1MB 压缩封面/插图零整图缓冲边解压边解码。
// Streaming raw ZIP DEFLATE reader (~47KB PSRAM via ROM tinfl 32KB ring + 4KB chunk buffer on ESP32-S3)
// enabling zero full-file buffer decoding for >1MB DEFLATED EPUB covers and illustrations.
typedef struct {
    FILE    *f;
    uint64_t comp_off;
    size_t   comp_len;
    size_t   comp_rem;
    size_t   uncomp_len;
    uint8_t  peek_buf[16];
    size_t   peek_len;
    size_t   peek_pos;
    bool     eof;
    bool     err;
#ifdef ESP_PLATFORM
    tinfl_decompressor *decomp;
    uint8_t            *in_buf;
    size_t              in_cap;
    size_t              in_avail;
    size_t              in_pos;
    uint8_t            *out_ring;
    size_t              ring_write;
    size_t              ring_read;
    size_t              ring_avail;
    bool                need_refill;
    bool                inflate_done;
    uint32_t            iter;
#else
    uint8_t *host_plain;
    size_t   host_len;
    size_t   host_pos;
    uint8_t *budget_probe;
#endif
} deflate_stream_t;

static void deflate_stream_close(deflate_stream_t *ds) {
    if (!ds) return;
#ifdef ESP_PLATFORM
    hal_psram_free(ds->out_ring);
    hal_psram_free(ds->in_buf);
    hal_psram_free(ds->decomp);
    ds->out_ring = NULL;
    ds->in_buf   = NULL;
    ds->decomp   = NULL;
#else
    if (ds->host_plain) {
        free(ds->host_plain);
        ds->host_plain = NULL;
    }
    hal_psram_free(ds->budget_probe);
    ds->budget_probe = NULL;
#endif
}

static bool deflate_stream_init(deflate_stream_t *ds, FILE *f, uint64_t comp_off,
                                size_t comp_len, size_t uncomp_len) {
    if (!ds || !f || comp_len == 0U || uncomp_len == 0U ||
        comp_off > (uint64_t)LONG_MAX || comp_off + (uint64_t)comp_len > (uint64_t)LONG_MAX) {
        return false;
    }
    memset(ds, 0, sizeof(*ds));
    ds->f          = f;
    ds->comp_off   = comp_off;
    ds->comp_len   = comp_len;
    ds->comp_rem   = comp_len;
    ds->uncomp_len = uncomp_len;
    if (fseek(f, (long)comp_off, SEEK_SET) != 0) return false;

#ifdef ESP_PLATFORM
    ds->in_cap   = (comp_len < 4096U) ? comp_len : 4096U;
    ds->decomp   = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
    ds->in_buf   = (uint8_t *)hal_psram_alloc(ds->in_cap);
    ds->out_ring = (uint8_t *)hal_psram_alloc(TINFL_LZ_DICT_SIZE);
    if (!ds->decomp || !ds->in_buf || !ds->out_ring) {
        deflate_stream_close(ds);
        return false;
    }
    tinfl_init(ds->decomp);
    ds->need_refill = true;
    return true;
#else
    // 宿主机无 ROM tinfl：按真机等量 48KB PSRAM 预算记账并验证同一流式读接口。
    // Host has no ROM tinfl: reserve matching 48KB PSRAM budget and feed the exact same streaming reader API.
    ds->budget_probe = (uint8_t *)hal_psram_alloc(48U * 1024U);
    if (!ds->budget_probe) return false;
    uint8_t *comp = (uint8_t *)malloc(comp_len);
    ds->host_plain = (uint8_t *)malloc(uncomp_len);
    if (!comp || !ds->host_plain) {
        free(comp);
        deflate_stream_close(ds);
        return false;
    }
    bool ok = (fread(comp, 1, comp_len, f) == comp_len);
    int got = ok ? stbi_zlib_decode_noheader_buffer((char *)ds->host_plain, (int)uncomp_len,
                                                    (const char *)comp, (int)comp_len) : -1;
    free(comp);
    if (got <= 0) {
        deflate_stream_close(ds);
        return false;
    }
    ds->host_len = (size_t)got;
    return true;
#endif
}

static size_t deflate_stream_read(deflate_stream_t *ds, uint8_t *dst, size_t n) {
    if (!ds || n == 0U) return 0U;
    size_t got = 0U;
    while (got < n) {
        if (ds->peek_pos < ds->peek_len) {
            size_t avail = ds->peek_len - ds->peek_pos;
            size_t take  = (n - got < avail) ? (n - got) : avail;
            if (dst) memcpy(dst + got, ds->peek_buf + ds->peek_pos, take);
            ds->peek_pos += take;
            got          += take;
            continue;
        }
#ifdef ESP_PLATFORM
        if (ds->ring_avail > 0U) {
            size_t take = (n - got < ds->ring_avail) ? (n - got) : ds->ring_avail;
            if (dst) memcpy(dst + got, ds->out_ring + ds->ring_read, take);
            ds->ring_read  += take;
            ds->ring_avail -= take;
            got            += take;
            continue;
        }
        if (ds->eof || ds->err) break;
        if (ds->inflate_done) {
            ds->eof = true;
            break;
        }
        if ((++ds->iter & 15U) == 0U) hal_yield();
        if (ds->need_refill && ds->comp_rem > 0U) {
            size_t leftover = (ds->in_pos < ds->in_avail) ? (ds->in_avail - ds->in_pos) : 0U;
            if (leftover > 0U && ds->in_pos > 0U) {
                memmove(ds->in_buf, ds->in_buf + ds->in_pos, leftover);
            }
            ds->in_pos   = 0U;
            ds->in_avail = leftover;
            size_t space = ds->in_cap - ds->in_avail;
            if (space > 0U) {
                size_t want = (ds->comp_rem < space) ? ds->comp_rem : space;
                size_t rd   = fread(ds->in_buf + ds->in_avail, 1, want, ds->f);
                if (rd == 0U) {
                    ds->comp_rem = 0U;
                } else {
                    ds->in_avail += rd;
                    ds->comp_rem -= rd;
                }
            }
            ds->need_refill = false;
        }
        size_t in_bytes  = ds->in_avail - ds->in_pos;
        size_t out_bytes = TINFL_LZ_DICT_SIZE - ds->ring_write;
        mz_uint32 flags  = (ds->comp_rem > 0U) ? TINFL_FLAG_HAS_MORE_INPUT : 0U;
        tinfl_status st  = tinfl_decompress(ds->decomp, ds->in_buf + ds->in_pos, &in_bytes,
                                            ds->out_ring, ds->out_ring + ds->ring_write, &out_bytes, flags);
        ds->in_pos += in_bytes;
        if (out_bytes > 0U) {
            ds->ring_read  = ds->ring_write;
            ds->ring_avail = out_bytes;
            ds->ring_write = (ds->ring_write + out_bytes) & (TINFL_LZ_DICT_SIZE - 1U);
        }
        if (st == TINFL_STATUS_DONE) {
            ds->inflate_done = true;
            if (ds->ring_avail == 0U) {
                ds->eof = true;
                break;
            }
        } else if (st < 0) {
            ds->err = true;
            ds->eof = true;
            break;
        } else if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
            if (ds->comp_rem == 0U) {
                ds->eof = true;
                if (ds->ring_avail == 0U) break;
            } else if (in_bytes == 0U && out_bytes == 0U && ds->in_avail >= ds->in_cap && ds->in_pos == 0U) {
                ds->err = true;
                ds->eof = true;
                break;
            } else {
                ds->need_refill = true;
            }
        } else if (ds->in_pos >= ds->in_avail && ds->comp_rem > 0U) {
            ds->need_refill = true;
        }
#else
        if (ds->host_pos >= ds->host_len) {
            ds->eof = true;
            break;
        }
        size_t avail = ds->host_len - ds->host_pos;
        size_t take  = (n - got < avail) ? (n - got) : avail;
        if (dst) memcpy(dst + got, ds->host_plain + ds->host_pos, take);
        ds->host_pos += take;
        got          += take;
#endif
    }
    return got;
}

static int stbi_ds_read(void *user, char *data, int size) {
    deflate_stream_t *ds = (deflate_stream_t *)user;
    if (!ds || !data || size <= 0) return 0;
    return (int)deflate_stream_read(ds, (uint8_t *)data, (size_t)size);
}

static void stbi_ds_skip(void *user, int n) {
    deflate_stream_t *ds = (deflate_stream_t *)user;
    if (!ds || n <= 0) return;
    (void)deflate_stream_read(ds, NULL, (size_t)n);
}

static int stbi_ds_eof(void *user) {
    deflate_stream_t *ds = (deflate_stream_t *)user;
    if (!ds) return 1;
    if (ds->peek_pos < ds->peek_len) return 0;
#ifdef ESP_PLATFORM
    if (ds->ring_avail > 0U) return 0;
#else
    if (ds->host_pos < ds->host_len) return 0;
#endif
    return (ds->eof || ds->err) ? 1 : 0;
}

// 统一流式图片数据源：无缝支持内存缓冲、文件切片或 DEFLATE 解压流，供 PNG / BMP 流式解码复用。
// Unified image source supporting in-memory buffers, bounded FILE* slices, or DEFLATE streams.
typedef struct {
    FILE             *f;
    uint64_t          base_off;
    const uint8_t    *mem;
    deflate_stream_t *ds;
    uint64_t          size;
    uint64_t          pos;
} img_src_t;

static bool img_src_seek(img_src_t *s, uint64_t off) {
    if (!s || off > s->size) return false;
    if (s->ds) {
        if (off < s->pos) return false;
        uint64_t delta = off - s->pos;
        while (delta > 0ULL) {
            size_t step = (delta > 4096ULL) ? 4096U : (size_t)delta;
            size_t skipped = deflate_stream_read(s->ds, NULL, step);
            s->pos += (uint64_t)skipped;
            if (skipped != step) return false;
            delta -= (uint64_t)skipped;
        }
        return true;
    }
    if (s->f) {
        uint64_t abs_off = s->base_off + off;
        if (abs_off > (uint64_t)LONG_MAX || fseek(s->f, (long)abs_off, SEEK_SET) != 0) {
            return false;
        }
    }
    s->pos = off;
    return true;
}

static bool img_src_skip(img_src_t *s, uint64_t delta) {
    if (!s || delta > s->size - s->pos) return false;
    return img_src_seek(s, s->pos + delta);
}

static size_t img_src_read(img_src_t *s, uint8_t *dst, size_t n) {
    if (!s || !dst || n == 0U || s->pos >= s->size) return 0U;
    uint64_t rem = s->size - s->pos;
    if ((uint64_t)n > rem) n = (size_t)rem;
    if (s->ds) {
        size_t got = deflate_stream_read(s->ds, dst, n);
        s->pos += (uint64_t)got;
        return got;
    }
    if (s->f) {
        size_t got = fread(dst, 1, n, s->f);
        s->pos += (uint64_t)got;
        return got;
    }
    memcpy(dst, s->mem + s->pos, n);
    s->pos += (uint64_t)n;
    return n;
}

typedef struct {
    // 支持内存、磁盘切片或 DEFLATE 流三源流式输入 / Supports memory, file slice, or DEFLATE stream JPEG input
    file_stream_t    *fs;
    deflate_stream_t *ds;
    const uint8_t    *mem;
    size_t            mem_len;
    size_t            mem_pos;
    uint8_t          *band_buf;
    uint16_t          dst_w;
    uint16_t          dst_h;
    uint16_t          crop_x;
    uint16_t          crop_y;
    uint16_t          crop_w;
    uint16_t          crop_h;
    int               band_y0;
    int               band_h;
    int               next_dy;
    bool              done_early;
    stream_dither_t   dither;
} tjpgd_stream_ctx_t;

static size_t tjpgd_stream_in_func(JDEC *jd, uint8_t *buff, size_t nbyte) {
    tjpgd_stream_ctx_t *ctx = (tjpgd_stream_ctx_t *)jd->device;
    if (ctx->ds) {
        return deflate_stream_read(ctx->ds, buff, nbyte);
    }
    if (ctx->fs) {
        return file_stream_read(ctx->fs, buff, nbyte);
    }
    size_t rem = ctx->mem_len - ctx->mem_pos;
    if (nbyte > rem) nbyte = rem;
    if (buff && nbyte > 0U) memcpy(buff, ctx->mem + ctx->mem_pos, nbyte);
    ctx->mem_pos += nbyte;
    return nbyte;
}

static void tjpgd_stream_flush_band(tjpgd_stream_ctx_t *ctx, bool force_all) {
    if (ctx->band_y0 < 0 || ctx->band_h <= 0) return;
    while (ctx->next_dy < (int)ctx->dst_h) {
        int sy = (int)ctx->crop_y + (int)(((uint64_t)ctx->next_dy * (uint64_t)ctx->crop_h) / ctx->dst_h);
        if (!force_all && sy >= ctx->band_y0 + ctx->band_h) break;
        int ry = sy - ctx->band_y0;
        if (ry < 0) ry = 0;
        if (ry >= ctx->band_h) ry = ctx->band_h - 1;
        stream_dither_push_row(&ctx->dither, &ctx->band_buf[(size_t)ry * ctx->dst_w]);
        ctx->next_dy++;
    }
}

static int tjpgd_stream_out_func(JDEC *jd, void *bitmap, JRECT *rect) {
    tjpgd_stream_ctx_t *ctx = (tjpgd_stream_ctx_t *)jd->device;
#if JD_FORMAT == 2
    const uint8_t *yplane = (const uint8_t *)bitmap;
#else
    const uint8_t *rgb = (const uint8_t *)bitmap;
#endif
    const int bw = (int)(rect->right - rect->left + 1);
    const int bh = (int)(rect->bottom - rect->top + 1);

    if (ctx->band_y0 >= 0 && (int)rect->top != ctx->band_y0) {
        tjpgd_stream_flush_band(ctx, false);
        ctx->band_y0 = -1;
        ctx->band_h  = 0;
    }
    if (ctx->next_dy >= (int)ctx->dst_h) {
        ctx->done_early = true;
        return 0;
    }
    if ((int)rect->bottom < (int)ctx->crop_y) return 1;
    if ((int)rect->top >= (int)(ctx->crop_y + ctx->crop_h)) {
        tjpgd_stream_flush_band(ctx, true);
        ctx->done_early = true;
        return 0;
    }

    if (ctx->band_y0 < 0) {
        hal_yield();
        ctx->band_y0 = (int)rect->top;
        ctx->band_h  = (bh > 16) ? 16 : bh;
        memset(ctx->band_buf, 0xFF, (size_t)ctx->dst_w * (size_t)ctx->band_h);
    }

    int rx0 = (int)rect->left;
    int rx1 = (int)rect->right + 1;
    if (rx0 < (int)ctx->crop_x) rx0 = (int)ctx->crop_x;
    if (rx1 > (int)(ctx->crop_x + ctx->crop_w)) rx1 = (int)(ctx->crop_x + ctx->crop_w);
    if (rx0 >= rx1 || ctx->dst_w == 0 || ctx->crop_w == 0) return 1;

    // 精确切分当前 MCU 对应的目标列区间 [dx0, dx1)，无接缝且不覆写相邻 MCU。
    // Exact half-open destination column partition [dx0, dx1) for this MCU with zero gaps or overlap.
    int dx0 = (int)((((uint64_t)(rx0 - (int)ctx->crop_x) * (uint64_t)ctx->dst_w) + ctx->crop_w - 1U) / ctx->crop_w);
    int dx1 = (int)((((uint64_t)(rx1 - (int)ctx->crop_x) * (uint64_t)ctx->dst_w) + ctx->crop_w - 1U) / ctx->crop_w);
    if (dx0 < 0) dx0 = 0;
    if (dx1 > (int)ctx->dst_w) dx1 = (int)ctx->dst_w;
    if (dx0 >= dx1) return 1;

    // 与 tjpgdcnf.h 的 JD_FORMAT 保持编译期一致：JD_FORMAT=2 直读 1B/px 原生 Y 灰度平面，避免按 RGB 3x 跨步越界破坏壁纸。
    // Stay compile-time matched with tjpgdcnf.h JD_FORMAT: read native 1B/px Y plane for JD_FORMAT=2 to avoid 3x stride corruption.
    const int copy_h = (bh < ctx->band_h) ? bh : ctx->band_h;
    for (int ry = 0; ry < copy_h; ++ry) {
#if JD_FORMAT == 2
        const uint8_t *srow = &yplane[(size_t)ry * (size_t)bw];
#else
        const uint8_t *srow = &rgb[(size_t)ry * (size_t)bw * 3U];
#endif
        uint8_t       *drow = &ctx->band_buf[(size_t)ry * ctx->dst_w];
        for (int dx = dx0; dx < dx1; ++dx) {
            int sx = (int)ctx->crop_x + (int)(((uint64_t)dx * (uint64_t)ctx->crop_w) / ctx->dst_w) - (int)rect->left;
            if (sx < 0) sx = 0;
            if (sx >= bw) sx = bw - 1;
#if JD_FORMAT == 2
            drow[dx] = srow[sx];
#else
            const uint8_t *p = &srow[(size_t)sx * 3U];
            drow[dx] = (uint8_t)((77U * p[0] + 150U * p[1] + 29U * p[2]) >> 8);
#endif
        }
    }
    return 1;
}

static bool decode_jpeg_stream_4bpp(file_stream_t *fs, deflate_stream_t *ds,
                                    const uint8_t *mem, size_t mem_len,
                                    uint16_t max_w, uint16_t max_h,
                                    bool binary_halftone_only, bool cover_crop,
                                    pp_decoded_image_t *out_img) {
    const size_t work_sz = 8192U;
    uint8_t *work = (uint8_t *)hal_psram_alloc(work_sz);
    if (!work) return false;

    tjpgd_stream_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fs      = fs;
    ctx.ds      = ds;
    ctx.mem     = mem;
    ctx.mem_len = mem_len;
    ctx.band_y0 = -1;

    JDEC jd;
    bool ok = false;
    if (jd_prepare(&jd, tjpgd_stream_in_func, work, work_sz, &ctx) == JDR_OK &&
        jd.width > 0 && jd.height > 0 &&
        jd.width <= PP_TJPGD_MAX_DIM && jd.height <= PP_TJPGD_MAX_DIM &&
        (uint64_t)jd.width * (uint64_t)jd.height <= PP_TJPGD_MAX_PX) {
        uint16_t dst_w = 0, dst_h = 0;
        if (cover_crop) {
            dst_w = max_w;
            dst_h = max_h;
        } else {
            compute_aspect_fit(jd.width, jd.height, max_w, max_h, &dst_w, &dst_h);
        }
        clamp_fit_arena(&dst_w, &dst_h, s_img_cap);
        const uint16_t stride = (uint16_t)((dst_w + 1U) / 2U);
        if ((size_t)stride * dst_h <= s_img_cap) {
            uint16_t full_cx = 0, full_cy = 0, full_cw = jd.width, full_ch = jd.height;
            if (cover_crop) {
                compute_aspect_cover_crop(jd.width, jd.height, dst_w, dst_h,
                                          &full_cx, &full_cy, &full_cw, &full_ch);
            }
            uint8_t scale = 0;
            while (scale < 3 && (full_cw >> (scale + 1)) >= dst_w &&
                   (full_ch >> (scale + 1)) >= dst_h) {
                scale++;
            }
            uint16_t scaled_w = (uint16_t)(jd.width >> scale);
            uint16_t scaled_h = (uint16_t)(jd.height >> scale);
            if (scaled_w < 1) scaled_w = 1;
            if (scaled_h < 1) scaled_h = 1;

            ctx.dst_w = dst_w;
            ctx.dst_h = dst_h;
            if (cover_crop) {
                compute_aspect_cover_crop(scaled_w, scaled_h, dst_w, dst_h,
                                          &ctx.crop_x, &ctx.crop_y, &ctx.crop_w, &ctx.crop_h);
            } else {
                ctx.crop_x = 0;
                ctx.crop_y = 0;
                ctx.crop_w = scaled_w;
                ctx.crop_h = scaled_h;
            }

            ctx.band_buf = (uint8_t *)hal_psram_alloc((size_t)dst_w * 16U);
            if (ctx.band_buf) {
                stream_dither_init(&ctx.dither, dst_w, dst_h, binary_halftone_only, s_img_arena);
                JRESULT rc = jd_decomp(&jd, tjpgd_stream_out_func, scale);
                if (rc == JDR_OK || (rc == JDR_INTR && ctx.done_early)) {
                    tjpgd_stream_flush_band(&ctx, true);
                    stream_dither_finish(&ctx.dither);
                    out_img->width           = dst_w;
                    out_img->height          = dst_h;
                    out_img->stride          = stride;
                    out_img->is_grayscale_16 = !binary_halftone_only;
                    out_img->pixels_4bpp     = s_img_arena;
                    ok = true;
                } else {
                    stream_dither_finish(&ctx.dither);
                }
                hal_psram_free(ctx.band_buf);
            }
        }
    }
    hal_psram_free(work);
    return ok;
}

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint8_t extract_masked_u8(uint32_t px, uint32_t mask) {
    if (mask == 0U) return 0U;
    uint32_t v = px & mask;
    uint32_t m = mask;
    while ((m & 1U) == 0U) {
        v >>= 1;
        m >>= 1;
    }
    if (m == 0U) return 0U;
    return (uint8_t)(((uint64_t)v * 255ULL + (uint64_t)(m >> 1)) / (uint64_t)m);
}

static bool decode_bmp_stream_4bpp(img_src_t *src, uint16_t max_w, uint16_t max_h,
                                   bool binary_halftone_only, bool cover_crop,
                                   pp_decoded_image_t *out_img) {
    if (!src || src->size < 54ULL) return false;
    const uint64_t fsz = src->size;
    if (!img_src_seek(src, 0ULL)) return false;
    uint8_t hdr[54];
    if (img_src_read(src, hdr, sizeof(hdr)) != sizeof(hdr)) return false;
    if (hdr[0] != 'B' || hdr[1] != 'M') return false;

    const uint32_t pixel_off   = rd_le32(hdr + 10);
    const uint32_t dib_size    = rd_le32(hdr + 14);
    const int32_t  raw_w       = (int32_t)rd_le32(hdr + 18);
    const int32_t  raw_h       = (int32_t)rd_le32(hdr + 22);
    const uint16_t planes      = rd_le16(hdr + 26);
    const uint16_t bpp         = rd_le16(hdr + 28);
    const uint32_t compression = rd_le32(hdr + 30);
    const uint32_t clr_used    = rd_le32(hdr + 46);

    const int64_t abs_h = (raw_h < 0) ? -(int64_t)raw_h : (int64_t)raw_h;
    if (dib_size < 40U || dib_size > 4096U || (uint64_t)pixel_off >= fsz ||
        planes != 1U || raw_w <= 0 || raw_w > 16384 || abs_h <= 0 || abs_h > 16384) {
        return false;
    }
    if (compression != 0U && !(compression == 3U && (bpp == 16U || bpp == 32U))) {
        return false;
    }
    if (bpp != 1U && bpp != 4U && bpp != 8U && bpp != 16U && bpp != 24U && bpp != 32U) {
        return false;
    }

    const uint16_t src_w = (uint16_t)raw_w;
    const uint16_t src_h = (uint16_t)abs_h;
    const bool top_down  = (raw_h < 0);
    const uint64_t row_bytes_64 = (((uint64_t)src_w * (uint64_t)bpp + 31ULL) / 32ULL) * 4ULL;
    if (row_bytes_64 == 0ULL || row_bytes_64 > 65536ULL) return false;
    const size_t row_bytes = (size_t)row_bytes_64;

    uint8_t pal_gray[256];
    memset(pal_gray, 0, sizeof(pal_gray));
    uint32_t rmask = 0x7C00U, gmask = 0x03E0U, bmask = 0x001FU;
    if (bpp <= 8U) {
        uint32_t n_pal = clr_used ? clr_used : (1U << bpp);
        if (n_pal > 256U) n_pal = 256U;
        if (!img_src_seek(src, 14ULL + (uint64_t)dib_size)) return false;
        for (uint32_t i = 0; i < n_pal; ++i) {
            uint8_t bgra[4];
            if (img_src_read(src, bgra, 4U) != 4U) return false;
            pal_gray[i] = (uint8_t)((77U * bgra[2] + 150U * bgra[1] + 29U * bgra[0]) >> 8);
        }
    } else if (compression == 3U) {
        uint8_t masks[12];
        if (!img_src_seek(src, 54ULL) || img_src_read(src, masks, sizeof(masks)) != sizeof(masks)) {
            return false;
        }
        rmask = rd_le32(masks + 0);
        gmask = rd_le32(masks + 4);
        bmask = rd_le32(masks + 8);
        if (!rmask && !gmask && !bmask) return false;
    } else if (bpp == 32U) {
        rmask = 0x00FF0000U;
        gmask = 0x0000FF00U;
        bmask = 0x000000FFU;
    }

    uint16_t dst_w = 0, dst_h = 0;
    if (cover_crop) {
        dst_w = max_w;
        dst_h = max_h;
    } else {
        compute_aspect_fit(src_w, src_h, max_w, max_h, &dst_w, &dst_h);
    }
    clamp_fit_arena(&dst_w, &dst_h, s_img_cap);
    const uint16_t stride = (uint16_t)((dst_w + 1U) / 2U);
    if ((size_t)stride * dst_h > s_img_cap) return false;

    uint16_t cx = 0, cy = 0, cw_src = src_w, ch_src = src_h;
    if (cover_crop) {
        compute_aspect_cover_crop(src_w, src_h, dst_w, dst_h, &cx, &cy, &cw_src, &ch_src);
    }

    uint8_t *row_buf   = (uint8_t *)hal_psram_alloc(row_bytes);
    uint8_t *line_gray = (uint8_t *)hal_psram_alloc(dst_w);
    if (!row_buf || !line_gray) {
        hal_psram_free(row_buf);
        hal_psram_free(line_gray);
        return false;
    }

    stream_dither_t dither;
    stream_dither_init(&dither, dst_w, dst_h, binary_halftone_only, s_img_arena);

    int last_sy = -1;
    bool ok = true;
    for (uint16_t dy = 0; dy < dst_h; ++dy) {
        uint32_t sy = (uint32_t)cy + (uint32_t)(((uint64_t)dy * (uint64_t)ch_src) / dst_h);
        if (sy >= src_h) sy = (uint32_t)src_h - 1U;
        if ((int)sy != last_sy) {
            uint32_t file_row = top_down ? sy : ((uint32_t)(src_h - 1U) - sy);
            uint64_t pos = (uint64_t)pixel_off + (uint64_t)file_row * (uint64_t)row_bytes;
            if (pos + (uint64_t)row_bytes > fsz ||
                !img_src_seek(src, pos) || img_src_read(src, row_buf, row_bytes) != row_bytes) {
                ok = false;
                break;
            }
            last_sy = (int)sy;
        }
        for (uint16_t dx = 0; dx < dst_w; ++dx) {
            uint32_t sx = (uint32_t)cx + (uint32_t)(((uint64_t)dx * (uint64_t)cw_src) / dst_w);
            if (sx >= src_w) sx = (uint32_t)src_w - 1U;
            uint8_t g = 255U;
            if (bpp == 24U) {
                const uint8_t *p = &row_buf[sx * 3U];
                g = (uint8_t)((77U * p[2] + 150U * p[1] + 29U * p[0]) >> 8);
            } else if (bpp == 32U) {
                uint32_t px = rd_le32(&row_buf[sx * 4U]);
                uint8_t r = (compression == 3U) ? extract_masked_u8(px, rmask) : (uint8_t)((px >> 16) & 0xFFU);
                uint8_t gn = (compression == 3U) ? extract_masked_u8(px, gmask) : (uint8_t)((px >> 8) & 0xFFU);
                uint8_t b = (compression == 3U) ? extract_masked_u8(px, bmask) : (uint8_t)(px & 0xFFU);
                g = (uint8_t)((77U * r + 150U * gn + 29U * b) >> 8);
            } else if (bpp == 16U) {
                uint32_t px = rd_le16(&row_buf[sx * 2U]);
                uint8_t r  = extract_masked_u8(px, rmask);
                uint8_t gn = extract_masked_u8(px, gmask);
                uint8_t b  = extract_masked_u8(px, bmask);
                g = (uint8_t)((77U * r + 150U * gn + 29U * b) >> 8);
            } else if (bpp == 8U) {
                g = pal_gray[row_buf[sx]];
            } else if (bpp == 4U) {
                uint8_t b = row_buf[sx >> 1];
                uint8_t idx = (sx & 1U) ? (b & 0x0FU) : (uint8_t)(b >> 4);
                g = pal_gray[idx];
            } else {
                uint8_t b = row_buf[sx >> 3];
                uint8_t idx = (uint8_t)((b >> (7U - (sx & 7U))) & 1U);
                g = pal_gray[idx];
            }
            line_gray[dx] = g;
        }
        stream_dither_push_row(&dither, line_gray);
    }

    stream_dither_finish(&dither);
    hal_psram_free(row_buf);
    hal_psram_free(line_gray);
    if (!ok) return false;

    out_img->width           = dst_w;
    out_img->height          = dst_h;
    out_img->stride          = stride;
    out_img->is_grayscale_16 = !binary_halftone_only;
    out_img->pixels_4bpp     = s_img_arena;
    return true;
}

typedef struct {
    uint16_t        src_w;
    uint16_t        src_h;
    uint16_t        dst_w;
    uint16_t        dst_h;
    uint16_t        crop_x;
    uint16_t        crop_y;
    uint16_t        crop_w;
    uint16_t        crop_h;
    uint8_t         bit_depth;
    uint8_t         color_type;
    uint8_t         bpp_filter;
    size_t          row_bytes;
    uint8_t        *prev_row;
    uint8_t        *cur_row;
    uint8_t        *line_gray;
    uint8_t         pal_gray[256];
    uint8_t         pal_alpha[256];
    uint16_t        pal_len;
    bool            has_trns_key;
    uint16_t        trns_r;
    uint16_t        trns_g;
    uint16_t        trns_b;
    uint8_t         cur_filter;
    size_t          cur_col;
    bool            need_filter;
    uint32_t        sy;
    uint16_t        next_dy;
    bool            error;
    stream_dither_t dither;
} png_row_stream_t;

static inline uint8_t png_paeth(int a, int b, int c) {
    int p  = a + b - c;
    int pa = p - a; if (pa < 0) pa = -pa;
    int pb = p - b; if (pb < 0) pb = -pb;
    int pc = p - c; if (pc < 0) pc = -pc;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

static bool png_unfilter_row(uint8_t filter, uint8_t *cur, const uint8_t *prev,
                             size_t row_bytes, uint8_t bpp) {
    switch (filter) {
        case 0:
            return true;
        case 1:
            for (size_t i = bpp; i < row_bytes; ++i) {
                cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
            }
            return true;
        case 2:
            for (size_t i = 0; i < row_bytes; ++i) {
                cur[i] = (uint8_t)(cur[i] + prev[i]);
            }
            return true;
        case 3:
            for (size_t i = 0; i < row_bytes; ++i) {
                int a = (i >= bpp) ? cur[i - bpp] : 0;
                int b = prev[i];
                cur[i] = (uint8_t)(cur[i] + ((a + b) >> 1));
            }
            return true;
        case 4:
            for (size_t i = 0; i < row_bytes; ++i) {
                int a = (i >= bpp) ? cur[i - bpp] : 0;
                int b = prev[i];
                int c = (i >= bpp) ? prev[i - bpp] : 0;
                cur[i] = (uint8_t)(cur[i] + png_paeth(a, b, c));
            }
            return true;
        default:
            return false;
    }
}

static uint8_t png_sample_pixel_gray(const png_row_stream_t *prs, uint32_t sx) {
    const uint8_t *row = prs->cur_row;
    const uint8_t bd = prs->bit_depth;
    switch (prs->color_type) {
        case 0: { // Grayscale (1/2/4/8/16-bit)
            uint16_t raw = 0;
            uint8_t g = 0;
            if (bd == 8U) {
                raw = row[sx];
                g   = (uint8_t)raw;
            } else if (bd == 16U) {
                raw = (uint16_t)(((uint16_t)row[sx * 2U] << 8) | row[sx * 2U + 1U]);
                g   = row[sx * 2U];
            } else {
                uint32_t bit_pos = sx * bd;
                uint32_t shift   = 8U - bd - (bit_pos & 7U);
                uint32_t mask    = (1U << bd) - 1U;
                raw = (uint16_t)((row[bit_pos >> 3] >> shift) & mask);
                g   = (uint8_t)((raw * 255U) / mask);
            }
            if (prs->has_trns_key && raw == prs->trns_r) return 255U;
            return g;
        }
        case 2: { // RGB (8/16-bit)
            uint16_t r16, g16, b16;
            uint8_t r, gn, b;
            if (bd == 8U) {
                const uint8_t *p = &row[sx * 3U];
                r16 = r = p[0]; g16 = gn = p[1]; b16 = b = p[2];
            } else {
                const uint8_t *p = &row[sx * 6U];
                r16 = (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
                g16 = (uint16_t)(((uint16_t)p[2] << 8) | p[3]);
                b16 = (uint16_t)(((uint16_t)p[4] << 8) | p[5]);
                r = p[0]; gn = p[2]; b = p[4];
            }
            if (prs->has_trns_key && r16 == prs->trns_r && g16 == prs->trns_g && b16 == prs->trns_b) {
                return 255U;
            }
            return (uint8_t)((77U * r + 150U * gn + 29U * b) >> 8);
        }
        case 3: { // Indexed palette (1/2/4/8-bit)
            uint8_t idx = 0;
            if (bd == 8U) {
                idx = row[sx];
            } else {
                uint32_t bit_pos = sx * bd;
                uint32_t shift   = 8U - bd - (bit_pos & 7U);
                uint32_t mask    = (1U << bd) - 1U;
                idx = (uint8_t)((row[bit_pos >> 3] >> shift) & mask);
            }
            if (idx >= prs->pal_len && prs->pal_len > 0U) idx = (uint8_t)(prs->pal_len - 1U);
            return blend_gray_alpha_white(prs->pal_gray[idx], prs->pal_alpha[idx]);
        }
        case 4: { // Gray + Alpha (8/16-bit)
            uint8_t g, a;
            if (bd == 8U) {
                g = row[sx * 2U];
                a = row[sx * 2U + 1U];
            } else {
                g = row[sx * 4U];
                a = row[sx * 4U + 2U];
            }
            return blend_gray_alpha_white(g, a);
        }
        case 6: { // RGBA (8/16-bit)
            uint8_t r, gn, b, a;
            if (bd == 8U) {
                const uint8_t *p = &row[sx * 4U];
                r = p[0]; gn = p[1]; b = p[2]; a = p[3];
            } else {
                const uint8_t *p = &row[sx * 8U];
                r = p[0]; gn = p[2]; b = p[4]; a = p[6];
            }
            uint8_t lum = (uint8_t)((77U * r + 150U * gn + 29U * b) >> 8);
            return blend_gray_alpha_white(lum, a);
        }
        default:
            return 255U;
    }
}

static bool png_row_stream_push(png_row_stream_t *prs, const uint8_t *data, size_t len) {
    size_t pos = 0U;
    while (pos < len && !prs->error && prs->sy < prs->src_h && prs->next_dy < prs->dst_h) {
        if (prs->need_filter) {
            prs->cur_filter  = data[pos++];
            prs->cur_col     = 0U;
            prs->need_filter = false;
            continue;
        }
        size_t need = prs->row_bytes - prs->cur_col;
        size_t take = (len - pos < need) ? (len - pos) : need;
        memcpy(prs->cur_row + prs->cur_col, data + pos, take);
        prs->cur_col += take;
        pos += take;

        if (prs->cur_col == prs->row_bytes) {
            if (!png_unfilter_row(prs->cur_filter, prs->cur_row, prs->prev_row,
                                  prs->row_bytes, prs->bpp_filter)) {
                prs->error = true;
                return false;
            }
            while (prs->next_dy < prs->dst_h) {
                uint32_t want_sy = (uint32_t)prs->crop_y +
                                   (uint32_t)(((uint64_t)prs->next_dy * (uint64_t)prs->crop_h) / prs->dst_h);
                if (want_sy >= prs->src_h) want_sy = (uint32_t)prs->src_h - 1U;
                if (want_sy > prs->sy) break;
                for (uint16_t dx = 0; dx < prs->dst_w; ++dx) {
                    uint32_t sx = (uint32_t)prs->crop_x +
                                  (uint32_t)(((uint64_t)dx * (uint64_t)prs->crop_w) / prs->dst_w);
                    if (sx >= prs->src_w) sx = (uint32_t)prs->src_w - 1U;
                    prs->line_gray[dx] = png_sample_pixel_gray(prs, sx);
                }
                stream_dither_push_row(&prs->dither, prs->line_gray);
                prs->next_dy++;
            }
            uint8_t *tmp  = prs->prev_row;
            prs->prev_row = prs->cur_row;
            prs->cur_row  = tmp;
            prs->sy++;
            prs->need_filter = true;
        }
    }
    return !prs->error;
}

typedef struct {
    img_src_t *src;
    uint32_t   idat_rem;
    bool       eof;
} png_idat_reader_t;

static bool png_idat_advance_next(png_idat_reader_t *ir) {
    if (ir->eof) return false;
    // 跳过当前 IDAT 末尾 4 字节 CRC，再探测下一块是否仍为 IDAT。
    // Skip the 4-byte CRC of the finished IDAT chunk and check whether another IDAT follows.
    if (!img_src_skip(ir->src, 4ULL)) {
        ir->eof = true;
        return false;
    }
    uint8_t ch[8];
    if (img_src_read(ir->src, ch, 8U) != 8U || memcmp(ch + 4, "IDAT", 4) != 0) {
        ir->eof = true;
        return false;
    }
    ir->idat_rem = rd_be32(ch);
    return true;
}

static size_t png_idat_read(png_idat_reader_t *ir, uint8_t *dst, size_t cap) {
    size_t got = 0U;
    while (got < cap && !ir->eof) {
        while (ir->idat_rem == 0U) {
            if (!png_idat_advance_next(ir)) return got;
        }
        size_t want = cap - got;
        if (want > ir->idat_rem) want = ir->idat_rem;
        size_t n = img_src_read(ir->src, dst + got, want);
        if (n == 0U) {
            ir->eof = true;
            break;
        }
        got += n;
        ir->idat_rem -= (uint32_t)n;
        if (ir->idat_rem == 0U) {
            (void)png_idat_advance_next(ir);
        }
    }
    return got;
}

static bool decode_png_stream_4bpp(img_src_t *src, uint16_t max_w, uint16_t max_h,
                                   bool binary_halftone_only, bool cover_crop,
                                   pp_decoded_image_t *out_img) {
    if (!src || src->size < 33ULL) return false;
    const uint64_t fsz = src->size;
    if (!img_src_seek(src, 0ULL)) return false;
    uint8_t sig[8];
    if (img_src_read(src, sig, 8U) != 8U || memcmp(sig, "\x89PNG\r\n\x1a\n", 8) != 0) {
        return false;
    }

    // 在 PSRAM 分配 png_row_stream_t（含调色板与抖动状态）以保持调用栈 <512B。
    // Allocate png_row_stream_t in PSRAM instead of stack to keep stack frames well under 512 bytes.
    png_row_stream_t *prs = (png_row_stream_t *)hal_psram_alloc(sizeof(png_row_stream_t));
    if (!prs) return false;
    memset(prs->pal_alpha, 0xFF, sizeof(prs->pal_alpha));
    prs->need_filter = true;

    bool got_ihdr = false;
    bool got_idat = false;
    uint32_t first_idat_len = 0U;
    uint8_t channels = 0U;

    for (int chunk_guard = 0; chunk_guard < 512; ++chunk_guard) {
        uint8_t ch[8];
        if (img_src_read(src, ch, 8U) != 8U) { hal_psram_free(prs); return false; }
        uint32_t clen = rd_be32(ch);
        if ((uint64_t)clen > 16ULL * 1024ULL * 1024ULL ||
            src->pos + (uint64_t)clen + 4ULL > fsz) {
            hal_psram_free(prs);
            return false;
        }
        if (memcmp(ch + 4, "IHDR", 4) == 0) {
            if (clen != 13U) { hal_psram_free(prs); return false; }
            uint8_t ih[13];
            if (img_src_read(src, ih, 13U) != 13U || !img_src_skip(src, 4ULL)) {
                hal_psram_free(prs);
                return false;
            }
            uint32_t w = rd_be32(ih + 0);
            uint32_t h = rd_be32(ih + 4);
            uint8_t bd = ih[8], ct = ih[9], comp = ih[10], filt = ih[11], interlace = ih[12];
            // 仅流式解码非交错 PNG；Adam7 交错图回退 stb_image。
            // Stream non-interlaced PNGs; Adam7 interlaced PNGs fall back to stb_image.
            if (w == 0U || h == 0U || w > 8192U || h > 8192U || comp != 0U || filt != 0U || interlace != 0U) {
                hal_psram_free(prs);
                return false;
            }
            if (ct == 0U && (bd == 1U || bd == 2U || bd == 4U || bd == 8U || bd == 16U)) channels = 1U;
            else if (ct == 2U && (bd == 8U || bd == 16U)) channels = 3U;
            else if (ct == 3U && (bd == 1U || bd == 2U || bd == 4U || bd == 8U)) channels = 1U;
            else if (ct == 4U && (bd == 8U || bd == 16U)) channels = 2U;
            else if (ct == 6U && (bd == 8U || bd == 16U)) channels = 4U;
            else { hal_psram_free(prs); return false; }
            prs->src_w      = (uint16_t)w;
            prs->src_h      = (uint16_t)h;
            prs->bit_depth  = bd;
            prs->color_type = ct;
            got_ihdr        = true;
        } else if (memcmp(ch + 4, "PLTE", 4) == 0) {
            if (!got_ihdr || clen == 0U || (clen % 3U) != 0U || clen > 768U) {
                hal_psram_free(prs);
                return false;
            }
            prs->pal_len = (uint16_t)(clen / 3U);
            for (uint16_t i = 0; i < prs->pal_len; ++i) {
                uint8_t rgb[3];
                if (img_src_read(src, rgb, 3U) != 3U) { hal_psram_free(prs); return false; }
                prs->pal_gray[i] = (uint8_t)((77U * rgb[0] + 150U * rgb[1] + 29U * rgb[2]) >> 8);
            }
            if (!img_src_skip(src, 4ULL)) { hal_psram_free(prs); return false; }
        } else if (memcmp(ch + 4, "tRNS", 4) == 0) {
            if (!got_ihdr || clen > 256U) {
                if (!img_src_skip(src, (uint64_t)clen + 4ULL)) { hal_psram_free(prs); return false; }
            } else {
                uint8_t trns[256];
                if (clen > 0U && img_src_read(src, trns, clen) != clen) { hal_psram_free(prs); return false; }
                if (!img_src_skip(src, 4ULL)) { hal_psram_free(prs); return false; }
                if (prs->color_type == 3U) {
                    for (uint32_t i = 0; i < clen && i < 256U; ++i) prs->pal_alpha[i] = trns[i];
                } else if (prs->color_type == 0U && clen >= 2U) {
                    prs->has_trns_key = true;
                    prs->trns_r = (uint16_t)(((uint16_t)trns[0] << 8) | trns[1]);
                } else if (prs->color_type == 2U && clen >= 6U) {
                    prs->has_trns_key = true;
                    prs->trns_r = (uint16_t)(((uint16_t)trns[0] << 8) | trns[1]);
                    prs->trns_g = (uint16_t)(((uint16_t)trns[2] << 8) | trns[3]);
                    prs->trns_b = (uint16_t)(((uint16_t)trns[4] << 8) | trns[5]);
                }
            }
        } else if (memcmp(ch + 4, "IDAT", 4) == 0) {
            if (!got_ihdr) { hal_psram_free(prs); return false; }
            first_idat_len = clen;
            got_idat = true;
            break;
        } else if (memcmp(ch + 4, "IEND", 4) == 0) {
            hal_psram_free(prs);
            return false;
        } else {
            if (!img_src_skip(src, (uint64_t)clen + 4ULL)) { hal_psram_free(prs); return false; }
        }
    }
    if (!got_ihdr || !got_idat || (prs->color_type == 3U && prs->pal_len == 0U)) {
        hal_psram_free(prs);
        return false;
    }

    const uint64_t row_bytes_64 = ((uint64_t)prs->src_w * (uint64_t)channels * (uint64_t)prs->bit_depth + 7ULL) / 8ULL;
    if (row_bytes_64 == 0ULL || row_bytes_64 > 65536ULL) {
        hal_psram_free(prs);
        return false;
    }
    prs->row_bytes  = (size_t)row_bytes_64;
    prs->bpp_filter = (uint8_t)(((uint32_t)channels * prs->bit_depth + 7U) / 8U);
    if (prs->bpp_filter < 1U) prs->bpp_filter = 1U;

    uint16_t dst_w = 0, dst_h = 0;
    if (cover_crop) {
        dst_w = max_w;
        dst_h = max_h;
    } else {
        compute_aspect_fit(prs->src_w, prs->src_h, max_w, max_h, &dst_w, &dst_h);
    }
    clamp_fit_arena(&dst_w, &dst_h, s_img_cap);
    const uint16_t stride = (uint16_t)((dst_w + 1U) / 2U);
    if ((size_t)stride * dst_h > s_img_cap) {
        hal_psram_free(prs);
        return false;
    }

    prs->dst_w  = dst_w;
    prs->dst_h  = dst_h;
    prs->crop_x = 0;
    prs->crop_y = 0;
    prs->crop_w = prs->src_w;
    prs->crop_h = prs->src_h;
    if (cover_crop) {
        compute_aspect_cover_crop(prs->src_w, prs->src_h, dst_w, dst_h,
                                  &prs->crop_x, &prs->crop_y, &prs->crop_w, &prs->crop_h);
    }

    prs->prev_row  = (uint8_t *)hal_psram_alloc(prs->row_bytes);
    prs->cur_row   = (uint8_t *)hal_psram_alloc(prs->row_bytes);
    prs->line_gray = (uint8_t *)hal_psram_alloc(dst_w);
    if (!prs->prev_row || !prs->cur_row || !prs->line_gray) {
        hal_psram_free(prs->prev_row);
        hal_psram_free(prs->cur_row);
        hal_psram_free(prs->line_gray);
        hal_psram_free(prs);
        return false;
    }

    stream_dither_init(&prs->dither, dst_w, dst_h, binary_halftone_only, s_img_arena);

    png_idat_reader_t ir = { .src = src, .idat_rem = first_idat_len, .eof = false };
    bool ok = false;

#ifdef ESP_PLATFORM
    // ESP32-S3 真机使用片上 ROM tinfl 32KB 环形窗口流式解压 IDAT，全程仅占 ~50-80KB PSRAM！
    // On ESP32-S3, stream IDAT through ROM tinfl with a 32KB ring buffer (~50-80KB total PSRAM).
    tinfl_decompressor *decomp = (tinfl_decompressor *)hal_psram_alloc(sizeof(tinfl_decompressor));
    const size_t in_cap = 4096U;
    uint8_t *in_buf   = (uint8_t *)hal_psram_alloc(in_cap);
    uint8_t *out_ring = (uint8_t *)hal_psram_alloc(TINFL_LZ_DICT_SIZE);
    if (decomp && in_buf && out_ring) {
        tinfl_init(decomp);
        size_t in_avail = 0U, in_pos = 0U, out_pos = 0U;
        bool need_refill = true;
        uint32_t iter = 0U;
        for (;;) {
            if ((++iter & 15U) == 0U) hal_yield();
            if (need_refill && !ir.eof) {
                size_t leftover = (in_pos < in_avail) ? (in_avail - in_pos) : 0U;
                if (leftover > 0U && in_pos > 0U) {
                    memmove(in_buf, in_buf + in_pos, leftover);
                }
                in_pos   = 0U;
                in_avail = leftover;
                if (in_avail < in_cap) {
                    size_t rd = png_idat_read(&ir, in_buf + in_avail, in_cap - in_avail);
                    in_avail += rd;
                }
                need_refill = false;
            }
            size_t in_bytes  = in_avail - in_pos;
            size_t out_bytes = TINFL_LZ_DICT_SIZE - out_pos;
            mz_uint32 flags  = TINFL_FLAG_PARSE_ZLIB_HEADER | (ir.eof ? 0U : TINFL_FLAG_HAS_MORE_INPUT);
            tinfl_status st  = tinfl_decompress(decomp, in_buf + in_pos, &in_bytes,
                                                out_ring, out_ring + out_pos, &out_bytes, flags);
            in_pos += in_bytes;
            if (out_bytes > 0U) {
                if (!png_row_stream_push(prs, out_ring + out_pos, out_bytes)) {
                    break;
                }
                out_pos = (out_pos + out_bytes) & (TINFL_LZ_DICT_SIZE - 1U);
                if (prs->next_dy >= prs->dst_h) {
                    ok = true;
                    break;
                }
            }
            if (st == TINFL_STATUS_DONE) {
                ok = (prs->next_dy >= prs->dst_h);
                break;
            }
            if (st < 0) break;
            if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
                if (ir.eof) break;
                if (in_bytes == 0U && out_bytes == 0U && in_avail >= in_cap && in_pos == 0U) break;
                need_refill = true;
            } else if (in_pos >= in_avail && !ir.eof) {
                need_refill = true;
            }
        }
    }
    hal_psram_free(out_ring);
    hal_psram_free(in_buf);
    hal_psram_free(decomp);
#else
    // 宿主机无 ROM miniz，用 stbi_zlib_decode_malloc 展开 IDAT 后分块喂入同一套流式行解码器以 100% 覆盖测试。
    // On host (no ROM miniz), inflate IDAT via stb_image zlib and feed 4KB chunks into the exact same row stream.
    size_t comp_cap = (first_idat_len > 4096U ? first_idat_len : 4096U);
    if (comp_cap > 16U * 1024U * 1024U) comp_cap = 16U * 1024U * 1024U;
    uint8_t *comp_buf = (uint8_t *)hal_psram_alloc(comp_cap);
    size_t comp_len = 0U;
    if (comp_buf) {
        while (!ir.eof && comp_len < 16U * 1024U * 1024U) {
            if (comp_len == comp_cap) {
                size_t next_cap = comp_cap * 2U;
                if (next_cap > 16U * 1024U * 1024U) next_cap = 16U * 1024U * 1024U;
                uint8_t *nb = (uint8_t *)hal_psram_alloc(next_cap);
                if (!nb) { comp_len = 0U; break; }
                memcpy(nb, comp_buf, comp_len);
                hal_psram_free(comp_buf);
                comp_buf = nb;
                comp_cap = next_cap;
            }
            size_t n = png_idat_read(&ir, comp_buf + comp_len, comp_cap - comp_len);
            if (n == 0U) break;
            comp_len += n;
        }
        if (comp_len > 0U) {
            uint64_t expect64 = ((uint64_t)prs->row_bytes + 1ULL) * (uint64_t)prs->src_h + 64ULL;
            int guess_sz = (expect64 < (uint64_t)INT_MAX) ? (int)expect64 : 16384;
            int raw_len = 0;
            char *raw = stbi_zlib_decode_malloc_guesssize((const char *)comp_buf, (int)comp_len,
                                                          guess_sz, &raw_len);
            hal_psram_free(comp_buf);
            comp_buf = NULL;
            if (raw && raw_len > 0) {
                const uint8_t *p = (const uint8_t *)raw;
                size_t rem = (size_t)raw_len;
                while (rem > 0U && !prs->error && prs->next_dy < prs->dst_h) {
                    size_t chunk = rem > 4096U ? 4096U : rem;
                    if (!png_row_stream_push(prs, p, chunk)) break;
                    p   += chunk;
                    rem -= chunk;
                }
                ok = (!prs->error && prs->next_dy >= prs->dst_h);
            }
            if (raw) stbi_image_free(raw);
        }
        hal_psram_free(comp_buf);
    }
#endif

    stream_dither_finish(&prs->dither);
    hal_psram_free(prs->prev_row);
    hal_psram_free(prs->cur_row);
    hal_psram_free(prs->line_gray);
    hal_psram_free(prs);
    if (!ok) return false;

    out_img->width           = dst_w;
    out_img->height          = dst_h;
    out_img->stride          = stride;
    out_img->is_grayscale_16 = !binary_halftone_only;
    out_img->pixels_4bpp     = s_img_arena;
    return true;
}

static bool stream_dither_stbi_pixels(const stbi_uc *pix, int sw, int sh, int req_ch,
                                      uint16_t max_w, uint16_t max_h,
                                      bool binary_halftone_only, bool cover_crop,
                                      pp_decoded_image_t *out_img) {
    uint16_t dst_w = 0, dst_h = 0;
    if (cover_crop) {
        dst_w = max_w;
        dst_h = max_h;
    } else {
        compute_aspect_fit((uint16_t)sw, (uint16_t)sh, max_w, max_h, &dst_w, &dst_h);
    }
    clamp_fit_arena(&dst_w, &dst_h, s_img_cap);
    const uint16_t stride = (uint16_t)((dst_w + 1U) / 2U);
    if ((size_t)stride * dst_h > s_img_cap) return false;

    uint16_t cx = 0, cy = 0, cw_src = (uint16_t)sw, ch_src = (uint16_t)sh;
    if (cover_crop) {
        compute_aspect_cover_crop((uint16_t)sw, (uint16_t)sh, dst_w, dst_h, &cx, &cy, &cw_src, &ch_src);
    }

    uint8_t *line_gray = (uint8_t *)hal_psram_alloc(dst_w);
    if (!line_gray) return false;

    stream_dither_t dither;
    stream_dither_init(&dither, dst_w, dst_h, binary_halftone_only, s_img_arena);

    for (uint16_t dy = 0; dy < dst_h; ++dy) {
        uint32_t sy = (uint32_t)cy + (uint32_t)(((uint64_t)dy * (uint64_t)ch_src) / dst_h);
        if (sy >= (uint32_t)sh) sy = (uint32_t)sh - 1U;
        if (req_ch == 1) {
            const uint8_t *srow = &pix[(size_t)sy * (size_t)sw];
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                uint32_t sx = (uint32_t)cx + (uint32_t)(((uint64_t)dx * (uint64_t)cw_src) / dst_w);
                if (sx >= (uint32_t)sw) sx = (uint32_t)sw - 1U;
                line_gray[dx] = srow[sx];
            }
        } else {
            const uint8_t *srow = &pix[(size_t)sy * (size_t)sw * 2U];
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                uint32_t sx = (uint32_t)cx + (uint32_t)(((uint64_t)dx * (uint64_t)cw_src) / dst_w);
                if (sx >= (uint32_t)sw) sx = (uint32_t)sw - 1U;
                const uint8_t *p = &srow[sx * 2U];
                line_gray[dx] = blend_gray_alpha_white(p[0], p[1]);
            }
        }
        stream_dither_push_row(&dither, line_gray);
    }

    stream_dither_finish(&dither);
    hal_psram_free(line_gray);
    out_img->width           = dst_w;
    out_img->height          = dst_h;
    out_img->stride          = stride;
    out_img->is_grayscale_16 = !binary_halftone_only;
    out_img->pixels_4bpp     = s_img_arena;
    return true;
}

static bool decode_stbi_file_fallback_4bpp(FILE *f, uint64_t slice_off, size_t slice_len,
                                           bool is_jpeg,
                                           uint16_t max_w, uint16_t max_h,
                                           bool binary_halftone_only, bool cover_crop,
                                           pp_decoded_image_t *out_img) {
    uint8_t *fbuf = (uint8_t *)hal_psram_alloc(2048U);
    if (!fbuf) return false;

    file_stream_t fs;
    file_stream_init(&fs, f, fbuf, 2048U, slice_off, (uint64_t)slice_len);
    if (fs.eof) {
        hal_psram_free(fbuf);
        return false;
    }
    stbi_io_callbacks cbs = {
        .read = stbi_fs_read,
        .skip = stbi_fs_skip,
        .eof  = stbi_fs_eof,
    };
    int sw = 0, sh = 0, comp = 0;
    const int req_ch = is_jpeg ? 1 : 2;
    stbi_uc *pix = stbi_load_from_callbacks(&cbs, &fs, &sw, &sh, &comp, req_ch);
    hal_psram_free(fbuf);
    if (!pix || sw <= 0 || sh <= 0) {
        if (pix) stbi_image_free(pix);
        return false;
    }
    bool ok = stream_dither_stbi_pixels(pix, sw, sh, req_ch, max_w, max_h,
                                        binary_halftone_only, cover_crop, out_img);
    stbi_image_free(pix);
    return ok;
}

static bool decode_image_to_4bpp_impl(const uint8_t *encoded, size_t encoded_len,
                                      uint16_t max_w, uint16_t max_h,
                                      bool binary_halftone_only,
                                      bool cover_crop,
                                      pp_decoded_image_t *out_img) {
    if (!encoded || encoded_len < 16 || !out_img || !s_img_arena || s_img_cap < 4096 || max_w == 0 || max_h == 0) {
        return false;
    }
    memset(out_img, 0, sizeof(*out_img));

    uint16_t dst_w = 0, dst_h = 0;
    uint8_t *gray_buf = NULL;
    bool decoded_ok = false;
    const bool is_jpeg = (encoded[0] == 0xFFU && encoded[1] == 0xD8U);
    const bool is_png  = (encoded_len >= 24U && memcmp(encoded, "\x89PNG\r\n\x1a\n", 8) == 0);
    const bool is_bmp  = (encoded_len >= 54U && encoded[0] == 'B' && encoded[1] == 'M');

    // 优先对非交错 PNG / BMP 走 ~32-64KB 流式低内存解码直写 4bpp 静态池，避免大插图触发 MB 级峰值分配。
    // Prefer low-RAM (~32-64KB) streaming decoders for PNG/BMP before falling back to stb_image.
    if (is_png) {
        img_src_t src = { .f = NULL, .base_off = 0ULL, .mem = encoded, .size = (uint64_t)encoded_len, .pos = 0ULL };
        if (decode_png_stream_4bpp(&src, max_w, max_h, binary_halftone_only, cover_crop, out_img)) {
            return true;
        }
    } else if (is_bmp) {
        img_src_t src = { .f = NULL, .base_off = 0ULL, .mem = encoded, .size = (uint64_t)encoded_len, .pos = 0ULL };
        if (decode_bmp_stream_4bpp(&src, max_w, max_h, binary_halftone_only, cover_crop, out_img)) {
            return true;
        }
    }

    // 优先使用 tjpgd 的 1/1、1/2、1/4、1/8 硬件式 DCT 缩放解码基线 JPEG：
    // 目标帧 <=192KB 时可做整帧直方图拉伸，大图直接走 ~28KB 流式带状解码以免挤压 8MB PSRAM 余量。
    // Fast path: baseline JPEG via tjpgd. Use full-frame histogram stretch only when <=192KB;
    // larger frames stream directly through the ~28KB banded decoder to preserve 8MB PSRAM headroom.
    if (is_jpeg) {
        const size_t work_sz = 8192U;
        uint8_t *work = (uint8_t *)hal_psram_alloc(work_sz);
        if (work) {
            JDEC jd;
            tjpgd_ctx_t ctx = { .src = encoded, .len = encoded_len, .pos = 0 };
            if (jd_prepare(&jd, tjpgd_in_func, work, (size_t)work_sz, &ctx) == JDR_OK &&
                jd.width > 0 && jd.height > 0 &&
                jd.width <= PP_TJPGD_MAX_DIM && jd.height <= PP_TJPGD_MAX_DIM &&
                (uint64_t)jd.width * (uint64_t)jd.height <= PP_TJPGD_MAX_PX) {
                if (cover_crop) {
                    dst_w = max_w;
                    dst_h = max_h;
                } else {
                    compute_aspect_fit(jd.width, jd.height, max_w, max_h, &dst_w, &dst_h);
                }
                clamp_fit_arena(&dst_w, &dst_h, s_img_cap);

                if ((size_t)dst_w * (size_t)dst_h <= 192U * 1024U) {
                    uint16_t full_cx = 0, full_cy = 0, full_cw = jd.width, full_ch = jd.height;
                    if (cover_crop) {
                        compute_aspect_cover_crop(jd.width, jd.height, dst_w, dst_h,
                                                  &full_cx, &full_cy, &full_cw, &full_ch);
                    }
                    uint8_t scale = 0;
                    while (scale < 3 && (full_cw >> (scale + 1)) >= dst_w &&
                           (full_ch >> (scale + 1)) >= dst_h) {
                        scale++;
                    }
                    uint16_t scaled_w = (uint16_t)(jd.width >> scale);
                    uint16_t scaled_h = (uint16_t)(jd.height >> scale);
                    if (scaled_w < 1) scaled_w = 1;
                    if (scaled_h < 1) scaled_h = 1;

                    ctx.dst_w = dst_w;
                    ctx.dst_h = dst_h;
                    if (cover_crop) {
                        compute_aspect_cover_crop(scaled_w, scaled_h, dst_w, dst_h,
                                                  &ctx.crop_x, &ctx.crop_y, &ctx.crop_w, &ctx.crop_h);
                    } else {
                        ctx.crop_x = 0;
                        ctx.crop_y = 0;
                        ctx.crop_w = scaled_w;
                        ctx.crop_h = scaled_h;
                    }

                    gray_buf = (uint8_t *)hal_psram_alloc((size_t)dst_w * dst_h);
                    if (gray_buf) {
                        memset(gray_buf, 0xFF, (size_t)dst_w * dst_h);
                        ctx.gray_dst = gray_buf;
                        if (jd_decomp(&jd, tjpgd_out_func, scale) == JDR_OK) {
                            decoded_ok = true;
                        } else {
                            hal_psram_free(gray_buf);
                            gray_buf = NULL;
                        }
                    }
                }
            }
            hal_psram_free(work);
        }
        // 大图或 PSRAM 紧张时改走 ~28KB 流式带状解码直写 4bpp 静态池。
        // For large frames or tight PSRAM headroom, decode via ~28KB banded streaming into the 4bpp arena.
        if (!decoded_ok &&
            decode_jpeg_stream_4bpp(NULL, NULL, encoded, encoded_len, max_w, max_h,
                                    binary_halftone_only, cover_crop, out_img)) {
            return true;
        }
    }

    // 回退路径：渐进式 JPEG 用 1 通道灰度（省 75% 内存），PNG/GIF/BMP 用 2 通道灰+透明（省 50% 内存且完美融合白底）。
    // Fallback path: 1-ch grey for progressive JPEG (4x less RAM) and 2-ch grey+alpha for PNG/GIF/BMP (2x less RAM).
    if (!decoded_ok) {
        int sw = 0, sh = 0, comp = 0;
        const int req_ch = is_jpeg ? 1 : 2;
        stbi_uc *pix = stbi_load_from_memory(encoded, (int)encoded_len, &sw, &sh, &comp, req_ch);
        if (!pix || sw <= 0 || sh <= 0) {
            if (pix) stbi_image_free(pix);
            return false;
        }
        if (cover_crop) {
            dst_w = max_w;
            dst_h = max_h;
        } else {
            compute_aspect_fit((uint16_t)sw, (uint16_t)sh, max_w, max_h, &dst_w, &dst_h);
        }
        clamp_fit_arena(&dst_w, &dst_h, s_img_cap);

        uint16_t cx = 0, cy = 0, cw_src = (uint16_t)sw, ch_src = (uint16_t)sh;
        if (cover_crop) {
            compute_aspect_cover_crop((uint16_t)sw, (uint16_t)sh, dst_w, dst_h, &cx, &cy, &cw_src, &ch_src);
        }

        gray_buf = (uint8_t *)hal_psram_alloc((size_t)dst_w * dst_h);
        if (!gray_buf) {
            bool ok = stream_dither_stbi_pixels(pix, sw, sh, req_ch, max_w, max_h,
                                                binary_halftone_only, cover_crop, out_img);
            stbi_image_free(pix);
            return ok;
        }
        const uint32_t step_x = ((uint32_t)cw_src << 16) / dst_w;
        for (uint16_t dy = 0; dy < dst_h; ++dy) {
            uint32_t sy = (uint32_t)cy + ((uint32_t)dy * (uint32_t)ch_src) / dst_h;
            if (sy >= (uint32_t)sh) sy = (uint32_t)sh - 1U;
            uint8_t *drow = &gray_buf[(size_t)dy * dst_w];
            uint32_t sx_fp = (uint32_t)cx << 16;
            if (req_ch == 1) {
                const uint8_t *srow = &pix[(size_t)sy * (size_t)sw];
                for (uint16_t dx = 0; dx < dst_w; ++dx) {
                    uint32_t sx = sx_fp >> 16;
                    if (sx >= (uint32_t)sw) sx = (uint32_t)sw - 1U;
                    sx_fp += step_x;
                    drow[dx] = srow[sx];
                }
            } else {
                const uint8_t *srow = &pix[(size_t)sy * (size_t)sw * 2U];
                for (uint16_t dx = 0; dx < dst_w; ++dx) {
                    uint32_t sx = sx_fp >> 16;
                    if (sx >= (uint32_t)sw) sx = (uint32_t)sw - 1U;
                    sx_fp += step_x;
                    const uint8_t *p = &srow[sx * 2U];
                    drow[dx] = blend_gray_alpha_white(p[0], p[1]);
                }
            }
        }
        stbi_image_free(pix);
        decoded_ok = true;
    }

    const uint16_t stride = (uint16_t)((dst_w + 1U) / 2U);
    const size_t need_4bpp = (size_t)stride * dst_h;
    if (need_4bpp > s_img_cap) {
        hal_psram_free(gray_buf);
        return false;
    }

    enhance_eink_contrast(gray_buf, (size_t)dst_w * dst_h);
    dither_gray8_to_4bpp(gray_buf, dst_w, dst_h, binary_halftone_only, s_img_arena);
    hal_psram_free(gray_buf);

    out_img->width           = dst_w;
    out_img->height          = dst_h;
    out_img->stride          = stride;
    out_img->is_grayscale_16 = !binary_halftone_only;
    out_img->pixels_4bpp     = s_img_arena;
    return true;
}

bool pp_image_decode_to_4bpp(const uint8_t *encoded, size_t encoded_len,
                             uint16_t max_w, uint16_t max_h,
                             bool binary_halftone_only,
                             pp_decoded_image_t *out_img) {
    return decode_image_to_4bpp_impl(encoded, encoded_len, max_w, max_h,
                                     binary_halftone_only, false, out_img);
}

bool pp_image_decode_cover_4bpp(const uint8_t *encoded, size_t encoded_len,
                                uint16_t target_w, uint16_t target_h,
                                bool binary_halftone_only,
                                pp_decoded_image_t *out_img) {
    return decode_image_to_4bpp_impl(encoded, encoded_len, target_w, target_h,
                                     binary_halftone_only, true, out_img);
}

bool pp_image_decode_file_slice_4bpp(FILE *f, uint64_t offset, size_t len,
                                     uint16_t max_w, uint16_t max_h,
                                     bool binary_halftone_only, bool cover_crop,
                                     pp_decoded_image_t *out_img) {
    if (!f || len < 16U || len > 16U * 1024U * 1024U || !out_img || !s_img_arena ||
        s_img_cap < 4096 || max_w == 0 || max_h == 0 ||
        offset > (uint64_t)LONG_MAX || offset + (uint64_t)len > (uint64_t)LONG_MAX) {
        return false;
    }
    memset(out_img, 0, sizeof(*out_img));

    if (fseek(f, (long)offset, SEEK_SET) != 0) return false;
    uint8_t magic[16];
    if (fread(magic, 1, sizeof(magic), f) != sizeof(magic)) return false;

    const bool is_jpeg = (magic[0] == 0xFFU && magic[1] == 0xD8U);
    const bool is_png  = (memcmp(magic, "\x89PNG\r\n\x1a\n", 8) == 0);
    const bool is_bmp  = (magic[0] == 'B' && magic[1] == 'M');
    bool ok = false;

    if (is_jpeg) {
        uint8_t *fbuf = (uint8_t *)hal_psram_alloc(2048U);
        if (fbuf) {
            file_stream_t fs;
            file_stream_init(&fs, f, fbuf, 2048U, offset, (uint64_t)len);
            if (!fs.eof) {
                ok = decode_jpeg_stream_4bpp(&fs, NULL, NULL, 0U, max_w, max_h,
                                             binary_halftone_only, cover_crop, out_img);
            }
            hal_psram_free(fbuf);
        }
    } else if (is_png) {
        img_src_t src = { .f = f, .base_off = offset, .mem = NULL, .size = (uint64_t)len, .pos = 0ULL };
        ok = decode_png_stream_4bpp(&src, max_w, max_h, binary_halftone_only, cover_crop, out_img);
    } else if (is_bmp) {
        img_src_t src = { .f = f, .base_off = offset, .mem = NULL, .size = (uint64_t)len, .pos = 0ULL };
        ok = decode_bmp_stream_4bpp(&src, max_w, max_h, binary_halftone_only, cover_crop, out_img);
    }

    if (!ok) {
        ok = decode_stbi_file_fallback_4bpp(f, offset, len, is_jpeg, max_w, max_h,
                                            binary_halftone_only, cover_crop, out_img);
    }
    return ok;
}

bool pp_image_decode_deflate_slice_4bpp(FILE *f, uint64_t comp_offset, size_t comp_len, size_t uncomp_len,
                                        uint16_t max_w, uint16_t max_h,
                                        bool binary_halftone_only, bool cover_crop,
                                        pp_decoded_image_t *out_img) {
    if (!f || comp_len == 0U || uncomp_len < 16U || uncomp_len > 16U * 1024U * 1024U ||
        comp_len > 16U * 1024U * 1024U || !out_img || !s_img_arena ||
        s_img_cap < 4096 || max_w == 0 || max_h == 0 ||
        comp_offset > (uint64_t)LONG_MAX || comp_offset + (uint64_t)comp_len > (uint64_t)LONG_MAX) {
        return false;
    }
    memset(out_img, 0, sizeof(*out_img));

    deflate_stream_t ds;
    if (!deflate_stream_init(&ds, f, comp_offset, comp_len, uncomp_len)) {
        return false;
    }
    uint8_t magic[16];
    size_t mlen = deflate_stream_read(&ds, magic, sizeof(magic));
    if (mlen < 16U) {
        deflate_stream_close(&ds);
        return false;
    }
    memcpy(ds.peek_buf, magic, mlen);
    ds.peek_len = mlen;
    ds.peek_pos = 0U;

    const bool is_jpeg = (magic[0] == 0xFFU && magic[1] == 0xD8U);
    const bool is_png  = (memcmp(magic, "\x89PNG\r\n\x1a\n", 8) == 0);
    const bool is_bmp  = (magic[0] == 'B' && magic[1] == 'M');
    bool ok = false;

    if (is_jpeg) {
        ok = decode_jpeg_stream_4bpp(NULL, &ds, NULL, 0U, max_w, max_h,
                                     binary_halftone_only, cover_crop, out_img);
    } else if (is_png) {
        img_src_t src = { .f = NULL, .base_off = 0ULL, .mem = NULL, .ds = &ds,
                          .size = (uint64_t)uncomp_len, .pos = 0ULL };
        ok = decode_png_stream_4bpp(&src, max_w, max_h, binary_halftone_only, cover_crop, out_img);
    } else if (is_bmp) {
        img_src_t src = { .f = NULL, .base_off = 0ULL, .mem = NULL, .ds = &ds,
                          .size = (uint64_t)uncomp_len, .pos = 0ULL };
        ok = decode_bmp_stream_4bpp(&src, max_w, max_h, binary_halftone_only, cover_crop, out_img);
    }
    deflate_stream_close(&ds);

    // 渐进式 JPEG / 交错 PNG / 自底向上 BMP 等回退至流式 stb_image 回调通道。
    // Fallback for progressive JPEG / interlaced PNG / bottom-up BMP via streaming stb_image callbacks.
    if (!ok && deflate_stream_init(&ds, f, comp_offset, comp_len, uncomp_len)) {
        stbi_io_callbacks cbs = {
            .read = stbi_ds_read,
            .skip = stbi_ds_skip,
            .eof  = stbi_ds_eof,
        };
        int sw = 0, sh = 0, comp = 0;
        const int req_ch = is_jpeg ? 1 : 2;
        stbi_uc *pix = stbi_load_from_callbacks(&cbs, &ds, &sw, &sh, &comp, req_ch);
        deflate_stream_close(&ds);
        if (pix && sw > 0 && sh > 0) {
            ok = stream_dither_stbi_pixels(pix, sw, sh, req_ch, max_w, max_h,
                                           binary_halftone_only, cover_crop, out_img);
        }
        if (pix) stbi_image_free(pix);
    }
    return ok;
}

bool pp_image_decode_cover_file_4bpp(const char *file_path,
                                     uint16_t target_w, uint16_t target_h,
                                     bool binary_halftone_only,
                                     pp_decoded_image_t *out_img) {
    if (!file_path || !file_path[0] || !out_img || !s_img_arena || s_img_cap < 4096 ||
        target_w == 0 || target_h == 0) {
        return false;
    }
    memset(out_img, 0, sizeof(*out_img));

    FILE *f = fopen(file_path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long fsz = ftell(f);
    if (fsz <= 16L || fsz > 16L * 1024L * 1024L) {
        fclose(f);
        return false;
    }
    bool ok = pp_image_decode_file_slice_4bpp(f, 0ULL, (size_t)fsz, target_w, target_h,
                                              binary_halftone_only, true, out_img);
    fclose(f);
    return ok;
}

bool pp_image_overlay_png_file(pp_canvas_t *c, const char *png_path) {
    if (!c || !c->fb || c->width == 0 || c->height == 0 || !png_path || !png_path[0]) return false;
    FILE *f = fopen(png_path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 1024L * 1024L || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    uint8_t *raw = (uint8_t *)hal_psram_alloc((size_t)sz);
    if (!raw) { fclose(f); return false; }
    if (fread(raw, 1, (size_t)sz, f) != (size_t)sz) {
        hal_psram_free(raw);
        fclose(f);
        return false;
    }
    fclose(f);

    int sw = 0, sh = 0, comp = 0;
    // 2 通道灰+透明省 50% 内存 / 2-channel grey+alpha cuts overlay RAM in half.
    stbi_uc *ga = stbi_load_from_memory(raw, (int)sz, &sw, &sh, &comp, 2);
    hal_psram_free(raw);
    if (!ga || sw <= 0 || sh <= 0) {
        if (ga) stbi_image_free(ga);
        return false;
    }

    uint16_t dw = 0, dh = 0;
    compute_aspect_fit((uint16_t)sw, (uint16_t)sh, c->width, c->height, &dw, &dh);
    const int ox = ((int)c->width - (int)dw) / 2;
    const int oy = (int)c->height - (int)dh; // 贴底/居中自然融合 / Bottom-centered signature overlay
    hal_display_mark_dirty((uint16_t)(ox < 0 ? 0 : ox), (uint16_t)(oy < 0 ? 0 : oy), dw, dh);

    for (uint16_t dy = 0; dy < dh; ++dy) {
        uint32_t sy = ((uint32_t)dy * (uint32_t)sh) / dh;
        for (uint16_t dx = 0; dx < dw; ++dx) {
            uint32_t sx = ((uint32_t)dx * (uint32_t)sw) / dw;
            const uint8_t *p = &ga[((size_t)sy * (size_t)sw + sx) * 2U];
            uint32_t alpha = p[1];
            if (alpha < 16U) continue;
            uint32_t fg4 = (p[0] >> 4) & 0x0FU;
            uint32_t bg4 = pp_canvas_get_pixel(c, ox + dx, oy + dy);
            uint32_t out4 = (fg4 * alpha + bg4 * (255U - alpha) + 127U) / 255U;
            pp_canvas_set_pixel(c, ox + dx, oy + dy, (uint8_t)out4);
        }
    }
    stbi_image_free(ga);
    return true;
}
