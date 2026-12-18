/* SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 * 中文：TJpgDec 分块缩小配置，直出 Y 灰度（JD_FORMAT=2）省去 2/3 色度 IDCT 与 RGB 转换。
 * English: TJpgDec block scaling with native Y-only grayscale output (JD_FORMAT=2).
 */
#define JD_SZBUF 1024
#define JD_FORMAT 2
#define JD_USE_SCALE 1
#define JD_TBLCLIP 0
#define JD_FASTDECODE 1
#define JD_DEFAULT_HUFFMAN 0
