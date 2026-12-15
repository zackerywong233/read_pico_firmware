/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：四阶段墨水屏页面插图管线：256 字节零爆内存头部尺寸预探、JPEG 硬件比例下采样、
 *       PNG 透明白底预乘、直方图 S 型对比度拉伸、Atkinson / Floyd-Steinberg 4bpp 抖动。
 *
 * English: Four-stage E-Ink illustration pipeline: <1ms 256-byte header dimension
 * probe, ratio-downsampled baseline JPEG + progressive JPEG/PNG/GIF/BMP decoding,
 * white-paper alpha premultiplication, S-curve contrast stretch, and 4bpp/1bpp dithering.
 *
 * 冻结：章节分页阶段只准调用 pp_image_probe_header，严禁在分页期全量解码像素。
 * Frozen: Chapter pagination must only call pp_image_probe_header; decode pixels lazily per visible page.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "pp_canvas.h"
#include "pp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 解码后的 4bpp 抖动位图结构 / Decoded 4bpp dithered image slice
typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t stride;               ///< (width + 1) / 2
    bool     is_grayscale_16;      ///< true = 16 灰阶需自动升级 GC16 / true triggers auto-GC16
    const uint8_t *pixels_4bpp;
} pp_decoded_image_t;

/// 绑定 512KB PSRAM Image Arena。/ Bind the 512KB static PSRAM image decode arena.
void pp_image_bind_arena(uint8_t *arena, size_t cap);

/// 第一阶段：仅解析前 256 字节文件头提取 (src_w, src_h)，耗时 <1ms，兼容 JPEG/PNG/GIF/BMP。
/// Stage 1: Probe image dimensions from up to 256 header bytes without decoding pixels.
bool pp_image_probe_header(const uint8_t *hdr, size_t len, uint16_t *out_w, uint16_t *out_h);

/// 第三阶段：流式下采样解码 + S 型对比度增强 + 4bpp Floyd-Steinberg / 1bpp Atkinson 抖动。
/// Stage 3: Ratio-downsample decode + S-curve contrast stretch + 4bpp/1bpp error diffusion dithering.
bool pp_image_decode_to_4bpp(const uint8_t *encoded, size_t encoded_len,
                             uint16_t max_w, uint16_t max_h,
                             bool binary_halftone_only,
                             pp_decoded_image_t *out_img);

/// 锁屏壁纸与真书封专用：等比铺满目标尺寸并居中裁切（Aspect-Fill），彻底消除任意长宽比图片四周白边。
/// Lockscreen wallpaper & cover decoder: aspect-fill center-crop to exact target dimensions with zero borders.
bool pp_image_decode_cover_4bpp(const uint8_t *encoded, size_t encoded_len,
                                uint16_t target_w, uint16_t target_h,
                                bool binary_halftone_only,
                                pp_decoded_image_t *out_img);

/// 锁屏壁纸零爆内存流式文件解码：直接从磁盘流式解码 JPG / PNG / BMP 并等比居中裁切至 4bpp 静态池，
/// 无需将整张图片或 812KB 灰度帧载入 PSRAM，适配 8MB PSRAM 真机余量及 >1.5MB 本地壁纸文件。
/// Low-RAM streaming file decoder for lockscreen wallpapers: streams JPG / PNG / BMP directly from
/// disk into the static 4bpp arena without allocating full-file or full-frame 8bpp PSRAM buffers.
bool pp_image_decode_cover_file_4bpp(const char *file_path,
                                     uint16_t target_w, uint16_t target_h,
                                     bool binary_halftone_only,
                                     pp_decoded_image_t *out_img);

/// 从已打开文件的指定字节区间 [offset, offset + len) 直接流式解码 JPG / PNG / BMP（供 EPUB/CBZ 无压缩条目零缓冲直解）。
/// Stream-decode a JPG / PNG / BMP directly from a bounded byte slice [offset, offset + len) of an open FILE*
/// (zero full-file buffer allocation for STORED entries inside large EPUB/CBZ archives).
bool pp_image_decode_file_slice_4bpp(FILE *f, uint64_t offset, size_t len,
                                     uint16_t max_w, uint16_t max_h,
                                     bool binary_halftone_only, bool cover_crop,
                                     pp_decoded_image_t *out_img);

/// 从已打开 ZIP 文件的原始 DEFLATE 压缩切片边解压边流式解码 JPG / PNG / BMP 至 4bpp 静态池
/// （全程仅占 ~47KB 解压窗口 + 流式解码缓冲，彻底消除 >1MB 压缩封面/插图的整图 PSRAM 分配失败）。
/// Stream-inflate and decode a raw DEFLATE image slice from an open ZIP FILE* directly into 4bpp
/// (~47KB inflate ring + streaming decoder; eliminates >1MB full-image PSRAM OOM on DEFLATED covers).
bool pp_image_decode_deflate_slice_4bpp(FILE *f, uint64_t comp_offset, size_t comp_len, size_t uncomp_len,
                                        uint16_t max_w, uint16_t max_h,
                                        bool binary_halftone_only, bool cover_crop,
                                        pp_decoded_image_t *out_img);

/// 在当前画布上居中/对齐叠加半透明 PNG 图层（用于 /sdcard/Lockscreen 自定义定格休眠签名）。
/// Alpha-composite a PNG file from disk onto the active 4bpp canvas (for Lockscreen overlays).
bool pp_image_overlay_png_file(pp_canvas_t *c, const char *png_path);

#ifdef __cplusplus
}
#endif
