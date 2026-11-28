/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：中文编码四步自动探测与零拷贝流式 Unicode 解码器（UTF-8 / GB18030 / GBK / UTF-16）。
 *
 * English: Four-step automatic CJK character encoding detector and zero-copy
 * streaming Unicode decoder (UTF-8, GB18030/GBK/GB2312, UTF-16LE/BE).
 *
 * 冻结：严禁将整本大体积 GBK 小说全量转码至 RAM，必须按码点流式解码并维护精确原文件字节偏移。
 * Frozen: Never transcode an entire multi-megabyte GBK file into RAM; stream
 * codepoint-by-codepoint while preserving exact raw byte offsets.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PP_ENC_UTF8 = 0,
    PP_ENC_UTF8_BOM,
    PP_ENC_GB18030,                ///< 超集兼容 GBK / GB2312 / Superset covering GBK & GB2312
    PP_ENC_UTF16_LE,
    PP_ENC_UTF16_BE,
} pp_encoding_t;

/// 从 /assets/gbk_to_ucs2.bin 加载 47,880 字节双字节映射表。
/// Load the 47,880-byte CP936/GBK -> UCS-2 lookup table from /assets/gbk_to_ucs2.bin.
bool pp_encoding_init(const char *assets_root);

/// 释放编码映射表。/ Free encoding lookup table.
void pp_encoding_shutdown(void);

/// 基于前 4KB 样本块执行四步高置信度编码探测，并输出起始跳过 BOM 字节数。
/// Detect text encoding from up to 4KB sample bytes and return BOM skip length.
pp_encoding_t pp_encoding_detect(const uint8_t *sample, size_t len, size_t *out_bom_bytes);

/// 返回编码可读短标签（如 "UTF-8" / "GBK" / "UTF-16"）。
/// Return human-readable short badge string for the encoding.
const char *pp_encoding_name(pp_encoding_t enc);

/// 从字节缓冲 *io_pos 解码下一个 Unicode 码点并精确推进 *io_pos。
/// Decode the next Unicode codepoint at buf[*io_pos] and advance *io_pos by exact raw bytes.
uint32_t pp_encoding_next_cp(pp_encoding_t enc, const uint8_t *buf, size_t len, size_t *io_pos);

/// 将单个 Unicode 码点编码为 UTF-8（返回写入字节数 1..4，不写结尾 '\0'）。
/// Encode one Unicode codepoint as UTF-8 bytes (returns 1..4).
size_t pp_utf8_encode(uint32_t cp, char out[4]);

#ifdef __cplusplus
}
#endif
