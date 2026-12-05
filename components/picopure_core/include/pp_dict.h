/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：零 GPL 本地离线词典查询引擎：原生兼容紧凑 .pdict 与 StarDict (.ifo/.idx[.gz]/.dict[.dz])，
 *       支持 /sdcard/Dicts 子目录递归扫描、免分词正向最大匹配（4字->1字）与含字回退、
 *       英文词形还原/大小写容错、缩字/扩词微调与词典加载状态诊断。
 *
 * English: Zero-GPL offline dictionary engine supporting compact .pdict and
 * StarDict (.ifo/.idx[.gz]/.dict[.dz]) across /sdcard/Dicts subdirectories,
 * with binary-search forward maximum matching (4->1 CJK chars), containing-word
 * fallback, English stemming/case fallback, shrink/expand, and load diagnostics.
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
    char     dict_name[48];            ///< 命中词典名称（内置词典为空或“内置词典”） / Matched dictionary name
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

/// 外置词典挂载与诊断摘要（供查词未命中提示与排障使用） / External dictionary load status & diagnostics
typedef struct {
    bool     sd_scanned;               ///< 是否已执行过 /sdcard/Dicts 扫描 / Whether SD Dicts scan ran
    bool     builtin_active;           ///< 内置 starter_dict.pdict 是否可用 / Whether built-in fallback is active
    uint8_t  external_count;           ///< 已成功启用的外置词典数量 / Number of loaded external dictionaries
    uint8_t  skipped_count;            ///< 扫描中因格式/缺失配套文件跳过的条目数 / Number of skipped files/packs
    uint32_t external_entries;         ///< 已启用外置词典总词条数 / Total entries across loaded external dicts
    char     external_names[128];      ///< 已启用外置词典名称列表（顿号分隔） / Summary of loaded external dict names
    char     last_issue[128];          ///< 最近一次加载跳过原因（无异常为空） / Last load/skip diagnostic message
} pp_dict_status_t;

/// 初始化离线词典子系统（挂载内置 starter_dict.pdict 并扫描 /sdcard/Dicts）。
/// Initialize offline dictionaries from /assets/starter_dict.pdict and /sdcard/Dicts.
bool pp_dict_init(const char *assets_root, const char *sd_dicts_dir);

/// 重新扫描 /sdcard/Dicts（USB 或无线传入新词包后调用，传 NULL 仅卸载外置词典）。
/// Reload external dictionaries in /sdcard/Dicts (pass NULL to unload external dicts only).
void pp_dict_reload_external(const char *sd_dicts_dir);

/// 获取当前外置词典加载状态与诊断信息。/ Query current dictionary load status and diagnostics.
void pp_dict_get_status(pp_dict_status_t *out_status);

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
