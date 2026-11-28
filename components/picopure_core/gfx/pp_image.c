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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../vendor/tjpgd.h"

#define PP_STBI_HEAP_LIMIT (4U * 1024U * 1024U)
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
        if (h < 0) h = -h;
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
        *out_w = (uint16_t)w;
        *out_h = (uint16_t)h;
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
    uint16_t       scaled_w;
    uint16_t       scaled_h;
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
    const uint8_t *rgb = (const uint8_t *)bitmap;
    const int bw = (int)(rect->right - rect->left + 1);

    int dy0 = (int)(((uint32_t)rect->top * ctx->dst_h) / ctx->scaled_h);
    int dy1 = (int)((((uint32_t)rect->bottom + 1U) * ctx->dst_h + ctx->scaled_h - 1U) / ctx->scaled_h);
    int dx0 = (int)(((uint32_t)rect->left * ctx->dst_w) / ctx->scaled_w);
    int dx1 = (int)((((uint32_t)rect->right + 1U) * ctx->dst_w + ctx->scaled_w - 1U) / ctx->scaled_w);
    if (dy1 > ctx->dst_h) dy1 = ctx->dst_h;
    if (dx1 > ctx->dst_w) dx1 = ctx->dst_w;

    for (int dy = dy0; dy < dy1; ++dy) {
        int sy = (int)(((uint32_t)dy * ctx->scaled_h) / ctx->dst_h) - (int)rect->top;
        if (sy < 0) sy = 0;
        if (sy > (int)(rect->bottom - rect->top)) sy = (int)(rect->bottom - rect->top);
        for (int dx = dx0; dx < dx1; ++dx) {
            int sx = (int)(((uint32_t)dx * ctx->scaled_w) / ctx->dst_w) - (int)rect->left;
            if (sx < 0) sx = 0;
            if (sx >= bw) sx = bw - 1;
            const uint8_t *p = &rgb[(sy * bw + sx) * 3];
            ctx->gray_dst[(size_t)dy * ctx->dst_w + dx] =
                (uint8_t)((77U * p[0] + 150U * p[1] + 29U * p[2]) >> 8);
        }
    }
    return 1;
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
    uint32_t *hist = (uint32_t *)hal_psram_alloc(256U * sizeof(uint32_t));
    if (!hist) return;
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
    hal_psram_free(hist);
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

// 误差扩散抖动量化为 4bpp：
// - binary_halftone_only == true : Atkinson 1-bit 超清网点（仅输出 0x0 与 0xF，适配 DU 极速刷屏）
// - binary_halftone_only == false: Floyd-Steinberg 4-bit 16 灰阶细腻抖动（自动触发 GC16）
static void dither_gray8_to_4bpp(const uint8_t *gray, uint16_t w, uint16_t h,
                                 bool binary_only, uint8_t *out_4bpp) {
    const uint16_t stride = (uint16_t)((w + 1U) / 2U);
    memset(out_4bpp, 0xFF, (size_t)stride * h);

    int16_t *err_rows = (int16_t *)hal_psram_alloc((size_t)(w + 4) * 3U * sizeof(int16_t));
    if (!err_rows) {
        for (uint16_t y = 0; y < h; ++y) {
            for (uint16_t x = 0; x < w; ++x) {
                uint8_t v = gray[(size_t)y * w + x];
                uint8_t g4 = binary_only ? (v < 128 ? 0x0U : 0xFU) : (uint8_t)(v >> 4);
                uint8_t *p = &out_4bpp[(size_t)y * stride + (x >> 1)];
                if ((x & 1) == 0) *p = (uint8_t)((*p & 0x0FU) | (g4 << 4));
                else              *p = (uint8_t)((*p & 0xF0U) | g4);
            }
        }
        return;
    }

    const int rw = (int)w + 4;
    int16_t *r0 = err_rows;
    int16_t *r1 = err_rows + rw;
    int16_t *r2 = err_rows + rw * 2;

    for (uint16_t y = 0; y < h; ++y) {
        for (uint16_t x = 0; x < w; ++x) {
            int val = (int)gray[(size_t)y * w + x] + r0[x + 2];
            if (val < 0) val = 0;
            if (val > 255) val = 255;

            uint8_t g4;
            int quant8;
            if (binary_only) {
                g4     = (val < 128) ? PP_GRAY_BLACK : PP_GRAY_WHITE;
                quant8 = (g4 == PP_GRAY_BLACK) ? 0 : 255;
            } else {
                g4     = (uint8_t)((val * 15 + 127) / 255);
                quant8 = (int)g4 * 17;
            }

            uint8_t *p = &out_4bpp[(size_t)y * stride + (x >> 1)];
            if ((x & 1) == 0) *p = (uint8_t)((*p & 0x0FU) | (g4 << 4));
            else              *p = (uint8_t)((*p & 0xF0U) | g4);

            int err = val - quant8;
            if (binary_only) {
                // Atkinson dithering (diffuses 6/8 of error -> crisp E-Ink line art!)
                int e8 = err >> 3;
                r0[x + 3] += (int16_t)e8;
                r0[x + 4] += (int16_t)e8;
                r1[x + 1] += (int16_t)e8;
                r1[x + 2] += (int16_t)e8;
                r1[x + 3] += (int16_t)e8;
                r2[x + 2] += (int16_t)e8;
            } else {
                // Floyd-Steinberg 4bpp dithering
                r0[x + 3] += (int16_t)((err * 7) >> 4);
                r1[x + 1] += (int16_t)((err * 3) >> 4);
                r1[x + 2] += (int16_t)((err * 5) >> 4);
                r1[x + 3] += (int16_t)((err * 1) >> 4);
            }
        }
        int16_t *tmp = r0;
        r0 = r1;
        r1 = r2;
        r2 = tmp;
        memset(r2, 0, (size_t)rw * sizeof(int16_t));
    }
    hal_psram_free(err_rows);
}

static void clamp_fit_arena(uint16_t *io_w, uint16_t *io_h, size_t cap_4bpp) {
    if (!io_w || !io_h || cap_4bpp < 64) return;
    while (*io_w > 8 && *io_h > 8) {
        size_t stride = ((size_t)(*io_w) + 1U) / 2U;
        if (stride * (size_t)(*io_h) <= cap_4bpp) break;
        // 按比例微缩至安全落入 4bpp 静态池，绝不因 2x 放大或半量池而解码失败返回空白。
        // Proportionally scale down so the 4bpp output always fits inside the static arena.
        uint32_t nw = ((uint32_t)(*io_w) * 9U) / 10U;
        uint32_t nh = ((uint32_t)(*io_h) * 9U) / 10U;
        if (nw == *io_w) nw--;
        if (nh == *io_h) nh--;
        *io_w = (uint16_t)(nw < 8 ? 8 : nw);
        *io_h = (uint16_t)(nh < 8 ? 8 : nh);
    }
}

bool pp_image_decode_to_4bpp(const uint8_t *encoded, size_t encoded_len,
                             uint16_t max_w, uint16_t max_h,
                             bool binary_halftone_only,
                             pp_decoded_image_t *out_img) {
    if (!encoded || encoded_len < 16 || !out_img || !s_img_arena || s_img_cap < 4096) return false;
    memset(out_img, 0, sizeof(*out_img));

    uint16_t dst_w = 0, dst_h = 0;
    uint8_t *gray_buf = NULL;
    bool decoded_ok = false;
    const bool is_jpeg = (encoded[0] == 0xFFU && encoded[1] == 0xD8U);

    // 优先使用 tjpgd 的 1/1、1/2、1/4、1/8 硬件式 DCT 缩放解码基线 JPEG（8KB 工作池杜绝 JDR_MEM1）。
    // Fast path: baseline JPEG via tjpgd with 1/1..1/8 DCT downscaling and an 8KB workspace.
    if (is_jpeg) {
        const size_t work_sz = 8192U;
        uint8_t *work = (uint8_t *)hal_psram_alloc(work_sz);
        if (work) {
            JDEC jd;
            tjpgd_ctx_t ctx = { .src = encoded, .len = encoded_len, .pos = 0 };
            if (jd_prepare(&jd, tjpgd_in_func, work, (size_t)work_sz, &ctx) == JDR_OK &&
                jd.width > 0 && jd.height > 0) {
                compute_aspect_fit(jd.width, jd.height, max_w, max_h, &dst_w, &dst_h);
                clamp_fit_arena(&dst_w, &dst_h, s_img_cap);
                uint8_t scale = 0;
                while (scale < 3 && (jd.width >> (scale + 1)) >= dst_w &&
                       (jd.height >> (scale + 1)) >= dst_h) {
                    scale++;
                }
                ctx.dst_w    = dst_w;
                ctx.dst_h    = dst_h;
                ctx.scaled_w = (uint16_t)(jd.width >> scale);
                ctx.scaled_h = (uint16_t)(jd.height >> scale);
                if (ctx.scaled_w < 1) ctx.scaled_w = 1;
                if (ctx.scaled_h < 1) ctx.scaled_h = 1;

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
            hal_psram_free(work);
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
        compute_aspect_fit((uint16_t)sw, (uint16_t)sh, max_w, max_h, &dst_w, &dst_h);
        clamp_fit_arena(&dst_w, &dst_h, s_img_cap);
        gray_buf = (uint8_t *)hal_psram_alloc((size_t)dst_w * dst_h);
        if (!gray_buf) {
            stbi_image_free(pix);
            return false;
        }
        for (uint16_t dy = 0; dy < dst_h; ++dy) {
            uint32_t sy = ((uint32_t)dy * (uint32_t)sh) / dst_h;
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                uint32_t sx = ((uint32_t)dx * (uint32_t)sw) / dst_w;
                if (req_ch == 1) {
                    gray_buf[(size_t)dy * dst_w + dx] = pix[(size_t)sy * (size_t)sw + sx];
                } else {
                    const uint8_t *p = &pix[((size_t)sy * (size_t)sw + sx) * 2U];
                    uint32_t lum   = p[0];
                    uint32_t alpha = p[1];
                    // 透明像素与纯白纸底 255 融合，杜绝透明图标变黑块！
                    // Composite grey+alpha over pure white paper (255).
                    gray_buf[(size_t)dy * dst_w + dx] =
                        (uint8_t)((lum * alpha + 255U * (255U - alpha) + 127U) / 255U);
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

bool pp_image_overlay_png_file(pp_canvas_t *c, const char *png_path) {
    if (!c || !png_path || !png_path[0]) return false;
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
    stbi_uc *rgba = stbi_load_from_memory(raw, (int)sz, &sw, &sh, &comp, 4);
    hal_psram_free(raw);
    if (!rgba || sw <= 0 || sh <= 0) {
        if (rgba) stbi_image_free(rgba);
        return false;
    }

    uint16_t dw = 0, dh = 0;
    compute_aspect_fit((uint16_t)sw, (uint16_t)sh, c->width, c->height, &dw, &dh);
    const int ox = ((int)c->width - (int)dw) / 2;
    const int oy = (int)c->height - (int)dh; // 贴底/居中自然融合 / Bottom-centered signature overlay
    hal_display_mark_dirty((uint16_t)ox, (uint16_t)oy, dw, dh);

    for (uint16_t dy = 0; dy < dh; ++dy) {
        uint32_t sy = ((uint32_t)dy * (uint32_t)sh) / dh;
        for (uint16_t dx = 0; dx < dw; ++dx) {
            uint32_t sx = ((uint32_t)dx * (uint32_t)sw) / dw;
            const uint8_t *p = &rgba[((size_t)sy * (size_t)sw + sx) * 4U];
            uint32_t alpha = p[3];
            if (alpha < 16U) continue;
            uint32_t fg4 = ((77U * p[0] + 150U * p[1] + 29U * p[2]) >> 12) & 0x0FU;
            uint32_t bg4 = pp_canvas_get_pixel(c, ox + dx, oy + dy);
            uint32_t out4 = (fg4 * alpha + bg4 * (255U - alpha) + 127U) / 255U;
            pp_canvas_set_pixel(c, ox + dx, oy + dy, (uint8_t)out4);
        }
    }
    stbi_image_free(rgba);
    return true;
}
