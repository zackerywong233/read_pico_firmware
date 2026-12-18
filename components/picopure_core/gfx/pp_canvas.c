/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：4bpp 离屏画布与单帧脏矩形合并（Coalesced Paint）实现。
 *
 * English: 4bpp offscreen canvas and Coalesced Paint primitive implementation.
 *
 * 冻结：所有绘图仅写离屏帧缓冲并汇总脏矩形，由 pp_canvas_commit 单次触发墨水屏扫描。
 * Frozen: Paint exclusively to the offscreen buffer and accumulate dirty bounds;
 * trigger panel scanning once per transaction in pp_canvas_commit.
 */

#include "pp_canvas.h"

#include <string.h>

static void clip_and_mark(pp_canvas_t *c, int *x, int *y, int *w, int *h) {
    if (*w <= 0 || *h <= 0) {
        *w = 0; *h = 0;
        return;
    }
    int x0 = *x, y0 = *y;
    int x1 = x0 + *w, y1 = y0 + *h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->width) x1 = c->width;
    if (y1 > c->height) y1 = c->height;
    if (x1 <= x0 || y1 <= y0) {
        *w = 0; *h = 0;
        return;
    }
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
    if (c->track_dirty) {
        hal_display_mark_dirty((uint16_t)x0, (uint16_t)y0, (uint16_t)*w, (uint16_t)*h);
    }
}

bool pp_canvas_begin(pp_canvas_t *c) {
    if (!c) return false;
    uint8_t *fb = hal_display_begin_frame();
    if (!fb) return false;
    c->fb          = fb;
    c->width       = hal_display_width();
    c->height      = hal_display_height();
    c->stride      = (uint16_t)((c->width + 1U) / 2U);
    c->track_dirty = true;
    return true;
}

void pp_canvas_commit(epd_refresh_mode_t mode) {
    hal_display_commit_frame(mode);
}

void pp_canvas_clear(pp_canvas_t *c) {
    if (!c || !c->fb) return;
    memset(c->fb, 0xFF, (size_t)c->stride * c->height);
    if (c->track_dirty) {
        hal_display_mark_dirty(0, 0, c->width, c->height);
    }
}

void pp_canvas_fill_rect(pp_canvas_t *c, int x, int y, int w, int h, uint8_t gray4) {
    if (!c || !c->fb) return;
    clip_and_mark(c, &x, &y, &w, &h);
    if (w <= 0 || h <= 0) return;

    const uint8_t g = (uint8_t)(gray4 & 0x0FU);
    const uint8_t pair = (uint8_t)((g << 4) | g);
    const int x_end = x + w;

    for (int yy = y; yy < y + h; ++yy) {
        uint8_t *row = &c->fb[(size_t)yy * c->stride];
        int xx = x;
        if ((xx & 1) != 0 && xx < x_end) {
            row[xx >> 1] = (uint8_t)((row[xx >> 1] & 0xF0U) | g);
            xx++;
        }
        const int pairs = (x_end - xx) >> 1;
        if (pairs > 0) {
            memset(&row[xx >> 1], pair, (size_t)pairs);
            xx += pairs * 2;
        }
        if (xx < x_end) {
            row[xx >> 1] = (uint8_t)((row[xx >> 1] & 0x0FU) | (g << 4));
        }
    }
}

void pp_canvas_stroke_rect(pp_canvas_t *c, int x, int y, int w, int h, int thickness, uint8_t gray4) {
    if (!c || w <= 0 || h <= 0 || thickness <= 0) return;
    if (thickness * 2 >= w || thickness * 2 >= h) {
        pp_canvas_fill_rect(c, x, y, w, h, gray4);
        return;
    }
    pp_canvas_fill_rect(c, x, y, w, thickness, gray4);
    pp_canvas_fill_rect(c, x, y + h - thickness, w, thickness, gray4);
    pp_canvas_fill_rect(c, x, y + thickness, thickness, h - thickness * 2, gray4);
    pp_canvas_fill_rect(c, x + w - thickness, y + thickness, thickness, h - thickness * 2, gray4);
}

void pp_canvas_hline(pp_canvas_t *c, int x, int y, int w, uint8_t gray4) {
    pp_canvas_fill_rect(c, x, y, w, 1, gray4);
}

void pp_canvas_vline(pp_canvas_t *c, int x, int y, int h, uint8_t gray4) {
    pp_canvas_fill_rect(c, x, y, 1, h, gray4);
}

void pp_canvas_dashed_hline(pp_canvas_t *c, int x, int y, int w, int dash, int gap, uint8_t gray4) {
    if (!c || w <= 0 || dash <= 0 || gap < 0) return;
    const int x_end = x + w;
    for (int cur = x; cur < x_end; cur += dash + gap) {
        int seg = cur + dash <= x_end ? dash : (x_end - cur);
        pp_canvas_fill_rect(c, cur, y, seg, 1, gray4);
    }
}

void pp_canvas_dashed_vline(pp_canvas_t *c, int x, int y, int h, int dash, int gap, uint8_t gray4) {
    if (!c || h <= 0 || dash <= 0 || gap < 0) return;
    const int y_end = y + h;
    for (int cur = y; cur < y_end; cur += dash + gap) {
        int seg = cur + dash <= y_end ? dash : (y_end - cur);
        pp_canvas_fill_rect(c, x, cur, 1, seg, gray4);
    }
}

void pp_canvas_invert_rect(pp_canvas_t *c, int x, int y, int w, int h) {
    if (!c || !c->fb) return;
    clip_and_mark(c, &x, &y, &w, &h);
    if (w <= 0 || h <= 0) return;
    const int x_end = x + w;
    for (int yy = y; yy < y + h; ++yy) {
        uint8_t *row = &c->fb[(size_t)yy * c->stride];
        int xx = x;
        if ((xx & 1) != 0 && xx < x_end) {
            row[xx >> 1] ^= 0x0FU;
            xx++;
        }
        int pairs = (x_end - xx) >> 1;
        uint8_t *p = &row[xx >> 1];
        for (int k = 0; k < pairs; ++k) {
            p[k] ^= 0xFFU;
        }
        xx += pairs << 1;
        if (xx < x_end) {
            row[xx >> 1] ^= 0xF0U;
        }
    }
}

void pp_canvas_blit_4bpp(pp_canvas_t *c, int dst_x, int dst_y,
                         const uint8_t *src_4bpp, int src_w, int src_h) {
    if (!c || !c->fb || !src_4bpp || src_w <= 0 || src_h <= 0) return;
    int rx = dst_x, ry = dst_y, rw = src_w, rh = src_h;
    clip_and_mark(c, &rx, &ry, &rw, &rh);
    if (rw <= 0 || rh <= 0) return;

    const int src_stride = (src_w + 1) / 2;
    const int sx0 = rx - dst_x;
    const int sy0 = ry - dst_y;

    // 当源与目标水平奇偶对齐时走整行 memcpy 快路径，大幅加速插图与书封绘制。
    // Fast row memcpy path when source and destination x share nibble alignment.
    if ((sx0 & 1) == (rx & 1)) {
        for (int j = 0; j < rh; ++j) {
            const uint8_t *srow = &src_4bpp[(size_t)(sy0 + j) * src_stride];
            uint8_t       *drow = &c->fb[(size_t)(ry + j) * c->stride];
            int i = 0;
            if ((rx & 1) != 0 && i < rw) {
                uint8_t g = (uint8_t)(srow[sx0 >> 1] & 0x0FU);
                drow[rx >> 1] = (uint8_t)((drow[rx >> 1] & 0xF0U) | g);
                i++;
            }
            const int pairs = (rw - i) >> 1;
            if (pairs > 0) {
                memcpy(&drow[(rx + i) >> 1], &srow[(sx0 + i) >> 1], (size_t)pairs);
                i += pairs << 1;
            }
            if (i < rw) {
                uint8_t g = (uint8_t)(srow[(sx0 + i) >> 1] & 0xF0U);
                drow[(rx + i) >> 1] = (uint8_t)((drow[(rx + i) >> 1] & 0x0FU) | g);
            }
        }
        return;
    }

    // 奇偶错位路径：按行指针成对移位拼接写入，避免逐像素函数调用开销。
    // Unaligned nibble path: shift-combine whole bytes directly via row pointers.
    for (int j = 0; j < rh; ++j) {
        const uint8_t *srow = &src_4bpp[(size_t)(sy0 + j) * src_stride];
        uint8_t       *drow = &c->fb[(size_t)(ry + j) * c->stride];
        int sx = sx0;
        int dx = rx;
        int rem = rw;
        if ((dx & 1) != 0 && rem > 0) {
            uint8_t g = (uint8_t)(srow[sx >> 1] >> 4); // sx 为偶 / sx is even
            drow[dx >> 1] = (uint8_t)((drow[dx >> 1] & 0xF0U) | g);
            sx++; dx++; rem--;
        }
        // 此时 dx 为偶、sx 为奇：目标字节 = (srow[sx>>1] 低半字节 << 4) | (srow[(sx>>1)+1] 高半字节)
        const int pairs = rem >> 1;
        const uint8_t *sp = &srow[sx >> 1];
        uint8_t       *dp = &drow[dx >> 1];
        for (int k = 0; k < pairs; ++k) {
            dp[k] = (uint8_t)((uint8_t)(sp[k] << 4) | (uint8_t)(sp[k + 1] >> 4));
        }
        sx += pairs << 1;
        dx += pairs << 1;
        rem -= pairs << 1;
        if (rem > 0) {
            uint8_t g = (uint8_t)(srow[sx >> 1] & 0x0FU);
            drow[dx >> 1] = (uint8_t)((drow[dx >> 1] & 0x0FU) | (uint8_t)(g << 4));
        }
    }
}

static void fill_rect_unmarked(pp_canvas_t *c, int x, int y, int w, int h, uint8_t gray4) {
    if (!c || !c->fb || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > c->width) x1 = c->width;
    if (y1 > c->height) y1 = c->height;
    if (x1 <= x0 || y1 <= y0) return;

    const uint8_t g = (uint8_t)(gray4 & 0x0FU);
    const uint8_t pair = (uint8_t)((g << 4) | g);
    for (int yy = y0; yy < y1; ++yy) {
        uint8_t *row = &c->fb[(size_t)yy * c->stride];
        int xx = x0;
        if ((xx & 1) != 0 && xx < x1) {
            row[xx >> 1] = (uint8_t)((row[xx >> 1] & 0xF0U) | g);
            xx++;
        }
        const int pairs = (x1 - xx) >> 1;
        if (pairs > 0) {
            memset(&row[xx >> 1], pair, (size_t)pairs);
            xx += pairs * 2;
        }
        if (xx < x1) {
            row[xx >> 1] = (uint8_t)((row[xx >> 1] & 0x0FU) | (g << 4));
        }
    }
}

void pp_canvas_draw_qrcode(pp_canvas_t *c, int x, int y, int box_size,
                           const pp_qrcode_t *qr, bool draw_border) {
    if (!c || !qr || qr->size <= 0 || box_size <= 0) return;
    // 外框已一次标记整块脏区，内部暗模块直接写缓冲避免 ~800 次重复 mark_dirty。
    // Outer white fill marks the full QR box dirty once; draw dark modules directly without redundant mark_dirty calls.
    pp_canvas_fill_rect(c, x, y, box_size, box_size, PP_GRAY_WHITE);
    if (draw_border) {
        fill_rect_unmarked(c, x, y, box_size, 2, PP_GRAY_BLACK);
        fill_rect_unmarked(c, x, y + box_size - 2, box_size, 2, PP_GRAY_BLACK);
        fill_rect_unmarked(c, x, y + 2, 2, box_size - 4, PP_GRAY_BLACK);
        fill_rect_unmarked(c, x + box_size - 2, y + 2, 2, box_size - 4, PP_GRAY_BLACK);
    }
    const int total_mods = qr->size + 8; // 4-module quiet zone on each side
    int scale = box_size / total_mods;
    if (scale < 1) scale = 1;
    const int qr_px = qr->size * scale;
    const int ox = x + (box_size - qr_px) / 2;
    const int oy = y + (box_size - qr_px) / 2;

    for (int my = 0; my < qr->size; ++my) {
        for (int mx = 0; mx < qr->size; ++mx) {
            if (pp_qrcode_get(qr, mx, my)) {
                fill_rect_unmarked(c, ox + mx * scale, oy + my * scale, scale, scale, PP_GRAY_BLACK);
            }
        }
    }
}
