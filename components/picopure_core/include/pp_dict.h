/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：零 GPL 本地离线词典查询引擎：原生兼容紧凑 .pdict 与未压缩 StarDict (.ifo/.idx/.dict)，
 *       实现免分词“正向最大匹配”毫秒级二分查词（4字->1字）及英文词形还原、缩字/扩词微调。
 *
 * English: Zero-GPL offline dictionary engine supporting compact .pdict and
 * uncompressed StarDict (.ifo/.idx/.dict) with <3ms binary-search forward maximum
 * matching (4->1 CJK chars), English stem fallback, and word boundary shrink/expand.
 *
 * 冻结：严禁引入重型分词库或全量词条加载；查词必须在索引表上通过二分查找完成。
 * Frozen: No heavy tokenizer or full-payload RAM loads; lookup must binary-search sorted indices.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pp_typeset.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PP_DICT_MAX_CANDIDATES 4

/// 单条查词命中结果 / Dictionary entry match
typedef struct {
    char     headword[64];
    char     phonetic[64];
    char     definition[512];
    uint16_t glyph_start;              ///< 在当前阅读页 glyphs[] 中的高亮起点 / Highlight start glyph
    uint16_t glyph_end;                ///< 在当前阅读页 glyphs[] 中的高亮终点 / Highlight end glyph
} pp_dict_match_t;

/// 页面长按查词会话状态（支持 [-缩字] / [+扩词] 切换词长） / Active lookup session
typedef struct {
    bool            found;
    uint8_t         count;             ///< 命中的不同词长候选数（如 4字、2字、1字） / Matched lengths
    uint8_t         active_idx;        ///< 当前展示候选下标（0 为最长最大匹配） / Current candidate index
    pp_dict_match_t candidates[PP_DICT_MAX_CANDIDATES];
} pp_dict_result_t;

/// 初始化离线词典子系统（挂载内置 starter_dict.pdict 并扫描 /sdcard/Dicts）。
/// Initialize offline dictionaries from /assets/starter_dict.pdict and /sdcard/Dicts.
bool pp_dict_init(const char *assets_root, const char *sd_dicts_dir);

/// 重新扫描 /sdcard/Dicts（USB 或无线传入新词包后调用）。
/// Reload external dictionaries in /sdcard/Dicts.
void pp_dict_reload_external(const char *sd_dicts_dir);

/// 关闭打开的词典句柄。/ Close open dictionary files.
void pp_dict_shutdown(void);

/// 直接按精确 UTF-8 词头执行二分查找（供单元测试与跨词包检索）。
/// Exact UTF-8 headword binary search across loaded dictionaries.
bool pp_dict_lookup_exact(const char *headword_utf8, pp_dict_match_t *out_match);

/// 在已排版阅读页的指定字符下标触发免分词正向最大匹配查词。
/// Perform forward maximum-match lookup starting at glyph_index on a laid-out page.
bool pp_dict_lookup_on_page(const pp_typeset_page_t *page, int glyph_index,
                            pp_dict_result_t *out_res);

#ifdef __cplusplus
}
#endif
