/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：多格式流式电子书统一阅读引擎：
 *       原生支持 TXT、EPUB 2/3、Markdown (.md)、Mobipocket (.mobi/.azw/.prc 无 DRM)、
 *       FictionBook (.fb2 / .fb2.zip)、漫画归档 (.cbz)、离线网页 (.html/.htm) 与富文本 (.rtf)。
 *
 * English: Unified multi-format streaming e-book engine natively supporting TXT,
 * EPUB 2/3, Markdown (.md), DRM-free Mobipocket (.mobi/.azw/.prc), FictionBook
 * (.fb2/.fb2.zip), Comic Book Archive (.cbz), HTML (.html/.htm), and RTF (.rtf).
 *
 * 冻结：严禁一次性全书解压或全量预排；所有格式统一收敛至静态 PSRAM 池按需加载。
 * Frozen: Never unpack or pre-paginate an entire book; stream all formats within
 * the static PSRAM arenas.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pp_encoding.h"
#include "pp_store.h"
#include "pp_typeset.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PP_BOOK_MAX_CHAPTERS   2048
#define PP_BOOK_MAX_FOOTNOTES  32
#define PP_BOOK_HISTORY_DEPTH  64

/// 支持的本地电子书格式枚举 / Supported native e-book formats
typedef enum {
    PP_FMT_TXT  = 0,               ///< 纯文本 (.txt，自动 UTF-8/GB18030/UTF-16)
    PP_FMT_EPUB = 1,               ///< EPUB 2 / EPUB 3 / KePub (.epub)
    PP_FMT_MD   = 2,               ///< Markdown 文档与文集 (.md / .markdown)
    PP_FMT_MOBI = 3,               ///< PalmDOC / Mobipocket 无 DRM 电子书 (.mobi / .azw / .prc)
    PP_FMT_FB2  = 4,               ///< FictionBook 2.0 开放电子书 (.fb2 / .fb2.zip / .fbz)
    PP_FMT_CBZ  = 5,               ///< 漫画归档 (.cbz，自然序分页 + 4bpp/1bpp 抖动)
    PP_FMT_HTML = 6,               ///< 单文件离线网页书 (.html / .htm / .xhtml)
    PP_FMT_RTF  = 7,               ///< 富文本格式 (.rtf，支持 \uN 与 CP936 十六进制转义)
} pp_book_format_t;

/// 目录章节条目（同时供目录视图与 Plato 4px 底沿章节刻度条使用） / TOC chapter entry
typedef struct {
    char     title[PP_MAX_NAME];
    uint32_t offset_or_spine;          ///< 流式格式为文件字节偏移；结构化格式为 Spine 索引
    uint8_t  pct_mark;                 ///< 在全书中的近似百分比位置 0..100（画 4px 微刻度线）
} pp_chapter_entry_t;

/// 当前章节内的页内脚注条目 / Extracted chapter footnote
typedef struct {
    char id[32];
    char text[512];
} pp_footnote_entry_t;

/// 跨章/快跳撤回锚点（「后悔药 Jump Back」） / Jump-Back undo anchor
typedef struct {
    bool     valid;
    uint32_t spine_index;
    uint32_t byte_offset;
    uint16_t block_index;
    char     label[64];
} pp_jump_anchor_t;

/// 本章关键词搜索命中条目 / Chapter keyword search hit entry
typedef struct {
    uint32_t spine_index;
    uint16_t block_index;
    uint32_t offset;                   ///< 流式格式为文件字节偏移；结构化格式为块内码点偏移
    char     snippet[96];              ///< 命中上下文摘录（UTF-8） / Context snippet
} pp_search_hit_t;

/// 当前打开书籍会话句柄 / Active open book session
typedef struct pp_book_doc pp_book_doc_t;

/// 绑定 1MB 章节池与 512KB 解压池。/ Bind static PSRAM arenas for the book engine.
void pp_book_bind_arenas(pp_psram_arenas_t *arenas);

/// 判断文件名后缀是否属于墨简支持的 8 类电子书格式。
/// Return true if filename matches any supported e-book extension.
bool pp_book_is_supported_file(const char *filename);

/// 根据文件路径识别对应格式枚举。/ Detect pp_book_format_t from file path extension.
pp_book_format_t pp_book_detect_format(const char *path);

/// 返回标准大写短格式代号（如 "EPUB"、"MOBI"、"FB2"、"MD"，供 ORD-1 记录与角标展示）。
/// Return uppercase short format tag string (e.g. "EPUB", "MOBI", "FB2", "MD").
const char *pp_book_format_code(pp_book_format_t fmt);

/// 快速探取书籍真实书名与作者（支持 EPUB、MOBI/AZW、FB2/FB2.ZIP、Markdown Front-matter 与 HTML）。
/// Quickly peek embedded title and author metadata without loading full chapters.
bool pp_book_peek_metadata(const char *path, char *out_title, size_t title_cap,
                           char *out_author, size_t author_cap);

/// 兼容旧名：探取 EPUB 元数据。/ Backward-compatible alias for pp_book_peek_metadata.
bool pp_epub_peek_metadata(const char *path, char *out_title, size_t title_cap,
                           char *out_author, size_t author_cap);

/// 打开本地电子书，若 opt_resume 非空则毫秒级恢复至对应锚点。
/// Open any supported e-book and immediately position at opt_resume (or beginning).
pp_book_doc_t *pp_book_open(const char *path, const pp_config_t *cfg,
                            const pp_reading_anchor_t *opt_resume);

/// 关闭当前书籍并释放文件句柄。/ Close an open book and release file descriptors.
void pp_book_close(pp_book_doc_t *doc);

/// 浅睡/卸载 SD 卡前临时关闭书籍 FILE 句柄，保留内存目录、页缓存与阅读锚点。
/// Close the book FILE handle before SD unmount/sleep while preserving in-memory state & anchor.
void pp_book_suspend_file(pp_book_doc_t *doc);

/// 浅睡唤醒/重新挂载 SD 卡后恢复书籍 FILE 句柄（幂等）。
/// Reopen a suspended book FILE handle after SD remount/wake (idempotent).
bool pp_book_resume_file(pp_book_doc_t *doc);

/// 使用当前画布宽高与版式配置排版当前页（改字号/边距/横竖屏后调用即可原位重排）。
/// Lay out the active page at the current anchor for (canvas_w, canvas_h).
bool pp_book_layout_current(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                            const pp_config_t *cfg, pp_typeset_page_t *out_page);

/// 翻下一页（自动跨章）；返回 false 表示已到全书末页。
/// Advance to the next page (crossing spine chapters seamlessly); false at end of book.
bool pp_book_next_page(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                       const pp_config_t *cfg, pp_typeset_page_t *out_page);

/// 翻上一页（滑动反向窗口试排 + 历史锚点栈，自动跨回上一章末页）；false 表示已在全书首页。
/// Step back to the exact previous page; returns false at start of book.
bool pp_book_prev_page(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                       const pp_config_t *cfg, pp_typeset_page_t *out_page);

/// 空闲预排下一页并预热其字形到缓存，使下次翻页可零排版延迟直出。
/// Idle-prefetch the next page layout and warm its glyphs into the font cache.
bool pp_book_prefetch_next(pp_book_doc_t *doc, uint16_t canvas_w, uint16_t canvas_h,
                           const pp_config_t *cfg);

/// 跨章跳转（跳至指定目录项），自动保存 Jump Back 后悔药锚点。
/// Jump to a TOC chapter index while saving the previous position into out_undo.
bool pp_book_jump_chapter(pp_book_doc_t *doc, int chapter_idx,
                          uint16_t canvas_w, uint16_t canvas_h,
                          const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                          pp_typeset_page_t *out_page);

/// 精确跳至摘录或外部锚点位置，同时记录 Jump Back 后悔药锚点。
/// Jump directly to a saved excerpt/anchor position while saving out_undo.
bool pp_book_jump_to_anchor(pp_book_doc_t *doc, uint32_t spine_idx,
                            uint16_t block_idx, uint32_t offset,
                            uint16_t canvas_w, uint16_t canvas_h,
                            const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                            pp_typeset_page_t *out_page);

/// 快跳 ±N 页（快捷菜单 ±5 页步进），自动保存 Jump Back 后悔药锚点。
/// Step forward/backward by delta_pages (e.g. -5 / +5) and record out_undo.
bool pp_book_step_pages(pp_book_doc_t *doc, int delta_pages,
                        uint16_t canvas_w, uint16_t canvas_h,
                        const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                        pp_typeset_page_t *out_page);

/// 按全书百分比（0..100）直接跳转位置（菜单态底部进度条点按直跳），自动保存 Jump Back 锚点。
/// Jump directly to a 0..100% progress position (interactive progress bar seek) with Jump-Back undo.
bool pp_book_jump_percent(pp_book_doc_t *doc, uint8_t pct,
                          uint16_t canvas_w, uint16_t canvas_h,
                          const pp_config_t *cfg, pp_jump_anchor_t *out_undo,
                          pp_typeset_page_t *out_page);

/// 在当前已载入章节/流窗口内做零堆分配大小写不敏感关键词检索，返回命中条数。
/// Search the currently loaded chapter/window blocks case-insensitively without heap churn.
int pp_book_search_chapter(const pp_book_doc_t *doc, const char *query_utf8,
                           pp_search_hit_t *out_hits, int max_hits);

/// 一键撤回至跳转前保存的 Jump Back 锚点。
/// Restore the book position from a saved Jump-Back anchor.
bool pp_book_restore_jump(pp_book_doc_t *doc, const pp_jump_anchor_t *undo,
                          uint16_t canvas_w, uint16_t canvas_h,
                          const pp_config_t *cfg, pp_typeset_page_t *out_page);

/// 获取当前书籍基本属性与进度导出锚点。/ Query book metadata, TOC, footnotes, and lazy image decoder.
pp_book_format_t pp_book_format(const pp_book_doc_t *doc);
const char *pp_book_title(const pp_book_doc_t *doc);
const char *pp_book_badge(const pp_book_doc_t *doc);
const char *pp_book_chapter_title(const pp_book_doc_t *doc);
int         pp_book_current_chapter_index(const pp_book_doc_t *doc);
int         pp_book_chapter_count(const pp_book_doc_t *doc);
const pp_chapter_entry_t *pp_book_get_chapter(const pp_book_doc_t *doc, int idx);
uint8_t     pp_book_progress_pct(const pp_book_doc_t *doc);
void        pp_book_fill_anchor(const pp_book_doc_t *doc, pp_reading_anchor_t *out_anchor);
const char *pp_book_get_footnote(const pp_book_doc_t *doc, uint8_t fn_id);

/// 供 pp_typeset_render_page 与 1216×684 横屏看图灯箱按需解码内嵌插图（兼容 EPUB、CBZ 与 FB2）。
/// Lazy image decoder callback for inline figures and full-screen Lightbox (EPUB, CBZ, FB2).
bool pp_book_fetch_image(void *doc_ptr, uint16_t zip_entry_idx,
                         uint16_t target_w, uint16_t target_h,
                         bool binary_only, pp_decoded_image_t *out_img);

/// 从文件路径或文件名提取去除扩展名后的干净展示书名（内置手札返回"墨简·上手手札"）。
/// Extract clean display title from filename without extension (maps welcome_guide.epub cleanly).
void pp_book_clean_filename_title(const char *path_or_name, char *out, size_t cap);

/// 查询当前已打开书籍是否包含内嵌封面图（EPUB / CBZ / FB2）。
/// Return true if the open document embeds a cover image (EPUB / CBZ / FB2).
bool pp_book_has_cover(const pp_book_doc_t *doc);

/// 解码当前已打开书籍的内嵌封面图为 4bpp 灰阶位图（用于锁屏书封展示）。
/// Decode the open document's embedded cover image to 4bpp grayscale for lockscreen display.
bool pp_book_fetch_cover(pp_book_doc_t *doc, uint16_t target_w, uint16_t target_h,
                         pp_decoded_image_t *out_img);

/// 轻量按路径探取并解码书籍内嵌封面图（用于书架直接休眠时展示最近阅读书籍封面）。
/// Lightweight path-based embedded cover fetch for lockscreen display when no book is open.
bool pp_book_fetch_cover_from_path(const char *path, uint16_t target_w, uint16_t target_h,
                                   pp_decoded_image_t *out_img);

#ifdef __cplusplus
}
#endif
