/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：紧凑零依赖 ISO/IEC 18004 QR 二维码生成器（支持 Version 1..6 Byte 模式 EC-L），
 *       供无线传书专页离线渲染 Wi-Fi 连接码与管理台 URL 码。
 *
 * English: Compact zero-dependency ISO/IEC 18004 QR Code generator (Versions 1..6,
 * Byte mode, ECC Level L) for offline Wi-Fi and portal URL QR rendering on E-Ink.
 *
 * 冻结：纯静态栈缓冲计算，1bpp 精确模组输出，禁止抗锯齿模糊缩放。
 * Frozen: Pure stack-bounded computation with crisp 1bpp module output; never blur-scale.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PP_QR_MAX_VERSION 6
#define PP_QR_MAX_SIZE    (17 + 4 * PP_QR_MAX_VERSION) // 41x41

typedef struct {
    int     size;                                      ///< 模组边长（21..41） / Side modules (21..41)
    uint8_t modules[PP_QR_MAX_SIZE * PP_QR_MAX_SIZE];  ///< 1 = 黑模组，0 = 白模组 / 1 = dark, 0 = light
} pp_qrcode_t;

/// 将 UTF-8 文本编码为标准 QR 二维码矩阵（最多支持 134 字节）。
/// Encode a UTF-8 string (up to 134 bytes) into a standard ISO/IEC 18004 QR matrix.
bool pp_qrcode_encode_text(const char *text, pp_qrcode_t *out);

/// 查询 (x, y) 坐标是否为深色模组。
/// Return true if module (x, y) is dark.
static inline bool pp_qrcode_get(const pp_qrcode_t *qr, int x, int y) {
    if (!qr || x < 0 || y < 0 || x >= qr->size || y >= qr->size) return false;
    return (qr->modules[y * qr->size + x] & 1U) != 0;
}

#ifdef __cplusplus
}
#endif
