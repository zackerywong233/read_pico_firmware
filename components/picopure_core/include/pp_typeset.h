/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：W3C CLReq 中文与富文本流式排版引擎：标点避头尾、连续全角标点半宽挤压、
 *       中西文 0.22em 盘古微间距、破折号/省略号原子保连、四级自适应插图防截断、
 *       页内脚注外扩热区、长按查词字符坐标映射与横屏双栏摊开书页。
 *
 * English: W3C CLReq Chinese & rich-block typesetting engine implementing Kinsoku
 * line-break rules, Yakumono adjacent punctuation squeezing, 0.22em Pangu CJK-Latin
 * spacing, atomic em-dash/ellipsis pairs, 4-tier non-splitting image layout,
 * >=48x48px footnote hitboxes, per-glyph dictionary hitboxes, and two-column spread.
 *
 * 冻结：盘古微间距与标点挤压仅作用于渲染游标，严禁篡改底层字节偏移锚点。
 * Frozen: Apply Pangu spacing and punctuation squeezing strictly to visual pen X
 * coordinates without mutating source byte offset anchors.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pp_canvas.h"
#include "pp_font.h"
#include "pp_image.h"
#include "pp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PP_PAGE_MAX_GLYPHS    1400
#define PP_PAGE_MAX_IMAGES    4
#define PP_PAGE_MAX_FOOTNOTES 12
#define PP_PAGE_MAX_RULES     8

/// 输入富文本段落块类型（TXT 与 EPUB 统一汇入此流） / Unified input block kinds
typedef enum {
    PP_BLK_PARAGRAPH = 0,          ///< 正文段落（段首 2em 缩进 + 段距） / Body paragraph
    PP_BLK_HEADING   = 1,          ///< 章节标题（1.3x 加粗、无缩进） / Chapter heading
    PP_BLK_QUOTE     = 2,          ///< 引用块（左右内缩） / Blockquote
    PP_BLK_HR        = 3,          ///< 水平装饰细线 / Horizontal rule
    PP_BLK_IMAGE     = 4,          ///< 页面插图（含 256B 预探宽高与图注） / Illustration figure
} pp_block_kind_t;

/// 正文内嵌脚注角标引用描述 / Inline footnote anchor inside a text block
typedef struct {
    uint16_t char_index;           ///< 在该块码点数组中的起始索引 / Start codepoint index in block
    uint8_t  char_len;             ///< 角标字符长度（如 "[注1]" 为 4） / Codepoint count of marker
    uint8_t  footnote_id;          ///< 指向当前章脚注表的索引 / Index into chapter footnote table
} pp_inline_fn_t;

/// 待排版的单个语义块输入描述 / Input semantic block for the typesetter
typedef struct {
    pp_block_kind_t kind;
    uint32_t        src_offset;        ///< 块起始原文件偏移（或 EPUB 块内偏移） / Source byte/item offset
    uint32_t        src_end_offset;    ///< 块结束原文件偏移（排他，字节流格式有效） / Exclusive end byte offset (stream formats)
    const uint32_t *codepoints;        ///< 解码后的 Unicode 码点流 / Unicode codepoints
    const uint32_t *cp_byte_offsets;   ///< 每个码点对应的精确原文件偏移（可选） / Per-cp byte offsets
    uint32_t        cp_count;
    const pp_inline_fn_t *fn_refs;
    uint8_t         fn_ref_count;
    // 插图块专属元数据（kind == PP_BLK_IMAGE）
    uint16_t        img_src_w;
    uint16_t        img_src_h;
    uint16_t        img_entry_idx;     ///< EPUB ZIP 内条目索引 / ZIP entry index
    bool            img_full_bleed;    ///< <svg> 独页插画标志 / Full-bleed SVG/cover flag
    char            figcaption[128];   ///< <figcaption> 绑定图注文本 / Bound figure caption
} pp_rich_block_t;

#define PP_GLYPH_FLAG_PARA_START 0x01U ///< 新段落首字标记（供自然段选句与双栏分段） / First glyph of a paragraph

/// 已排版单页上的单字精确绘制与查词命中项 / Positioned glyph cell on a laid-out page
typedef struct {
    uint32_t codepoint;
    uint32_t byte_offset;
    int16_t  x;
    int16_t  y_top;
    uint8_t  font_size_px;
    uint8_t  advance_w;
    uint8_t  line_h;
    uint8_t  role;                     ///< pp_font_role_t
    int8_t   draw_dx;                  ///< 标点左留白挤压微调 / Optical left-bearing shift
    uint8_t  flags;                    ///< PP_GLYPH_FLAG_* 位标志 / Placement metadata flags
} pp_placed_glyph_t;

/// 已排版单页上的插图布局框 / Positioned figure on a laid-out page
typedef struct {
    int16_t  x;
    int16_t  y;
    uint16_t w;
    uint16_t h;
    uint16_t zip_entry_idx;
    char     caption[128];
    int16_t  caption_y;
} pp_placed_image_t;

/// 已排版单页上的脚注热区（视觉外框精确包络角标字符，触控热区独立外扩至 >= 56×56 px）
/// Inline footnote marker with exact visual bounds and expanded >=56x56px tap hitbox
typedef struct {
    pp_rect_t hitbox;
    pp_rect_t visual_rect;
    uint8_t   footnote_id;
} pp_placed_footnote_t;

/// 单屏排版结果快照（含双栏信息、起止锚点与自动 GC16 标志） / Laid-out page result
typedef struct {
    uint32_t start_offset;             ///< 本页首字符精确偏移锚点 / Exact start offset anchor
    uint32_t next_offset;              ///< 下一页起始偏移锚点 / Next page start offset
    uint16_t start_block_idx;          ///< EPUB 起始块号 / Start block index
    uint32_t start_cp_in_block;        ///< EPUB 起始块内字符下标 / Start codepoint index in block
    uint16_t next_block_idx;           ///< EPUB 下页块号 / Next page block index
    uint32_t next_cp_in_block;         ///< EPUB 下页块内字符下标 / Next page codepoint index
    bool     has_more;                 ///< 本章后续是否还有内容 / True if more content follows
    bool     has_grayscale_img;        ///< 第四阶段：自动升级 MODE_GC16 标志 / Auto-promote to GC16
    bool     two_column_active;        ///< 横屏双栏模式生效中 / True if 2-column spine drawn
    int16_t  spine_x;
    int16_t  spine_y0;
    int16_t  spine_y1;

    uint16_t             glyph_count;
    pp_placed_glyph_t    glyphs[PP_PAGE_MAX_GLYPHS];
    uint8_t              image_count;
    pp_placed_image_t    images[PP_PAGE_MAX_IMAGES];
    uint8_t              footnote_count;
    pp_placed_footnote_t footnotes[PP_PAGE_MAX_FOOTNOTES];
    uint8_t              rule_count;
    pp_rect_t            rules[PP_PAGE_MAX_RULES];
} pp_typeset_page_t;

/// 插图延迟解码回调原型：仅当真正渲染当前页时由阅读引擎从 EPUB ZIP 解码该张图片。
/// Lazy image decoder callback invoked only when painting a visible page.
typedef bool (*pp_image_fetch_fn)(void *user_ctx, uint16_t zip_entry_idx,
                                  uint16_t target_w, uint16_t target_h,
                                  bool binary_only, pp_decoded_image_t *out_img);

/* ---- 核心中文排版规则判别辅助（公开供单元测试直接断言） ---- */
/* ---- Core W3C CLReq Predicates (exposed for deterministic unit tests) ---- */

/// 是否为禁止出现在行首的避头标点。/ Return true if cp is forbidden at line start.
bool pp_cjk_is_line_start_forbidden(uint32_t cp);

/// 是否为禁止出现在行尾的避尾开标点。/ Return true if cp is forbidden at line end.
bool pp_cjk_is_line_end_forbidden(uint32_t cp);

/// 是否为全角开标点（左引号、左书名号、左括号等）。/ Return true if cp is fullwidth opening punct.
bool pp_cjk_is_open_punct(uint32_t cp);

/// 是否为全角闭标点（句逗、右引号、右书名号等）。/ Return true if cp is fullwidth closing punct.
bool pp_cjk_is_close_punct(uint32_t cp);

/// 是否需要在 prev_cp 与 next_cp 之间自动插入 0.22em 盘古微间距。
/// Return true if 0.22em Pangu breathing space applies between prev_cp and next_cp.
bool pp_cjk_needs_pangu_space(uint32_t prev_cp, uint32_t next_cp);

/// 对富文本块数组从 (start_blk, start_cp) 起流式排版一屏（竖屏单栏或横屏双栏）。
/// Lay out one screen page (single-column or landscape 2-column spread) from (start_blk, start_cp).
bool pp_typeset_layout_page(const pp_rich_block_t *blocks, size_t block_count,
                            uint16_t start_blk, uint32_t start_cp,
                            uint16_t canvas_w, uint16_t canvas_h,
                            const pp_config_t *cfg,
                            pp_typeset_page_t *out_page);

/// 将排版好的单页渲染至 4bpp 画布（支持高亮选词区间 [hl_start..hl_end) 与按需解码页面插图）。
/// Render a laid-out page onto the 4bpp canvas with optional word highlight and lazy image decode.
void pp_typeset_render_page(pp_canvas_t *c, const pp_typeset_page_t *page,
                            const pp_config_t *cfg,
                            int hl_glyph_start, int hl_glyph_end,
                            pp_image_fetch_fn img_fetcher, void *img_ctx);

/// 增强版单页渲染：支持对已保存摘录覆盖的字形索引绘制 1px 纸书铅笔下划线回显（underlined_mask 长度 >= glyph_count）。
/// Render a laid-out page with both active inverse selection and 1px underlines for saved excerpts.
void pp_typeset_render_page_ex(pp_canvas_t *c, const pp_typeset_page_t *page,
                               const pp_config_t *cfg,
                               int hl_glyph_start, int hl_glyph_end,
                               const uint8_t *underlined_mask,
                               pp_image_fetch_fn img_fetcher, void *img_ctx);

/// 提取单页纯文本摘要（供一键追加写入 /sdcard/读书摘录.md 使用）。
/// Extract clean UTF-8 plain text of the current page for Markdown clipping export.
size_t pp_typeset_extract_page_text(const pp_typeset_page_t *page, char *out_utf8, size_t cap);

/// 提取单页指定字形闭开区间 [start_glyph, end_glyph) 的精确 UTF-8 原文（不插入软折行伪空格）。
/// Extract exact UTF-8 text of glyphs[start_glyph .. end_glyph) without artificial wrap spaces.
size_t pp_typeset_extract_span_text(const pp_typeset_page_t *page,
                                    int start_glyph, int end_glyph,
                                    char *out_utf8, size_t cap);

/// 从种子字形索引自动识别所在完整自然句区间 [out_start, out_end)（含句末闭合引号）。
/// Expand a seed glyph index to its enclosing natural sentence span [out_start, out_end).
bool pp_typeset_select_sentence(const pp_typeset_page_t *page, int seed_glyph,
                                int *out_start, int *out_end);

/// 智能调整选句范围：mode=-1 上一句, +1 下一句, -2 向前扩一句, +2 向后扩一句, 0 选整段。
/// Adjust sentence selection: -1 prev, +1 next, -2 expand-prev, +2 expand-next, 0 whole paragraph.
bool pp_typeset_step_sentence(const pp_typeset_page_t *page,
                              int cur_start, int cur_end, int mode,
                              int *out_start, int *out_end);

/// 根据屏幕长按坐标 (x, y) 命中最近的字符索引（未命中返回 -1）。
/// Hit-test a touch coordinate (x, y) to the nearest glyph index on the page (-1 if none).
int pp_typeset_hit_glyph(const pp_typeset_page_t *page, int x, int y);

/// 检测老旧 TXT 连续窄行是否应启发式合并硬回车断行。
/// Return true if a line break between line_chars CJK glyphs ending with last_cp should unwrap.
bool pp_cjk_should_unwrap_hard_break(uint32_t last_cp, uint32_t next_first_cp, int line_char_len);

#ifdef __cplusplus
}
#endif
