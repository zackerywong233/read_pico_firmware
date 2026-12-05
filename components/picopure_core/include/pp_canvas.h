/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：4bpp (16 灰阶) 离屏画布与单帧脏矩形合并（Coalesced Paint）绘制原语库。
 *
 * English: 4bpp (16-grayscale) offscreen canvas and Coalesced Paint drawing primitives.
 *
 * 冻结：每字节严格高半字节左像素、低半字节右像素（0x0=纯黑，0xF=纯白）；绘制自动记脏区。
 * Frozen: Packed 2 pixels per byte (high nibble = left pixel, low nibble = right pixel;
 * 0x0 = black, 0xF = white); drawing operations automatically mark dirty bounds.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pp_qrcode.h"
#include "pp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *fb;                   ///< 4bpp 逻辑画布像素区 / 4bpp packed pixel buffer
    uint16_t width;                ///< 逻辑宽度（684 或 1216） / Logical width
    uint16_t height;               ///< 逻辑高度（1216 或 684） / Logical height
    uint16_t stride;               ///< 每行字节数 = (width + 1) / 2 / Bytes per scanline
    bool     track_dirty;          ///< true=同步汇报全局脏矩形（离屏缩略图置 false） / Report dirty rects to display HAL
} pp_canvas_t;

/// 开启单帧绘制事务并绑定当前旋转尺寸的画布。
/// Begin a coalesced frame transaction and initialize the canvas descriptor.
bool pp_canvas_begin(pp_canvas_t *c);

/// 提交当前单帧合并脏区至墨水屏。
/// Commit the coalesced frame transaction with the chosen waveform mode.
void pp_canvas_commit(epd_refresh_mode_t mode);

/// 清空整屏画布为纯白纸底（0xFF）并标记全屏脏区。
/// Clear the entire canvas to pure white (0xFF) and mark full-screen dirty.
void pp_canvas_clear(pp_canvas_t *c);

/// 写入单个 4-bit 灰阶像素（gray4 取值 0x0..0xF）。
/// Set one 4-bit grayscale pixel (gray4 in 0x0..0xF).
static inline void pp_canvas_set_pixel(pp_canvas_t *c, int x, int y, uint8_t gray4) {
    if (!c || !c->fb || x < 0 || y < 0 || x >= c->width || y >= c->height) return;
    uint8_t *p = &c->fb[(size_t)y * c->stride + (size_t)(x >> 1)];
    if ((x & 1) == 0) {
        *p = (uint8_t)((*p & 0x0FU) | ((gray4 & 0x0FU) << 4));
    } else {
        *p = (uint8_t)((*p & 0xF0U) | (gray4 & 0x0FU));
    }
}

/// 读取单个 4-bit 灰阶像素（返回 0x0..0xF）。
/// Read one 4-bit grayscale pixel (returns 0x0..0xF).
static inline uint8_t pp_canvas_get_pixel(const pp_canvas_t *c, int x, int y) {
    if (!c || !c->fb || x < 0 || y < 0 || x >= c->width || y >= c->height) return PP_GRAY_WHITE;
    uint8_t b = c->fb[(size_t)y * c->stride + (size_t)(x >> 1)];
    return (x & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
}

/// 填充实心矩形并自动累加脏区。/ Fill a solid rectangle and mark dirty.
void pp_canvas_fill_rect(pp_canvas_t *c, int x, int y, int w, int h, uint8_t gray4);

/// 绘制硬朗直角空心边框（支持线宽 thickness）。/ Draw a crisp rectangular border.
void pp_canvas_stroke_rect(pp_canvas_t *c, int x, int y, int w, int h, int thickness, uint8_t gray4);

/// 绘制水平细分割线。/ Draw a 1px horizontal hairline.
void pp_canvas_hline(pp_canvas_t *c, int x, int y, int w, uint8_t gray4);

/// 绘制垂直细分割线。/ Draw a 1px vertical hairline.
void pp_canvas_vline(pp_canvas_t *c, int x, int y, int h, uint8_t gray4);

/// 绘制虚线水平分割线。/ Draw a dashed horizontal rule.
void pp_canvas_dashed_hline(pp_canvas_t *c, int x, int y, int w, int dash, int gap, uint8_t gray4);

/// 绘制虚线垂直分割线。/ Draw a dashed vertical rule.
void pp_canvas_dashed_vline(pp_canvas_t *c, int x, int y, int h, int dash, int gap, uint8_t gray4);

/// 区域反色（用于选中高亮词条或反色胶囊）。/ Invert pixels inside a rectangle.
void pp_canvas_invert_rect(pp_canvas_t *c, int x, int y, int w, int h);

/// 贴入紧凑 4bpp 位图（高半字节左像素，每行 stride = (src_w + 1) / 2）。
/// Blit a packed 4bpp grayscale image onto the canvas.
void pp_canvas_blit_4bpp(pp_canvas_t *c, int dst_x, int dst_y,
                         const uint8_t *src_4bpp, int src_w, int src_h);

/// 零锯齿放大绘制 1bpp QR 二维码（含四周 4 模组静区留白与外细框）。
/// Render a crisp 1bpp QR code with a 4-module quiet zone and optional hairline border.
void pp_canvas_draw_qrcode(pp_canvas_t *c, int x, int y, int box_size,
                           const pp_qrcode_t *qr, bool draw_border);

#ifdef __cplusplus
}
#endif
