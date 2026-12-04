/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：W3C CLReq 中文排版算法实现：避头尾回溯与微两端对齐、连续标点半宽挤压、
 *       盘古 0.22em 间距、破折号/省略号不拆分、四级自适应插图分页与横屏双栏排版。
 *
 * English: Implementation of W3C CLReq CJK typesetting rules, Kinsoku backtracking
 * with micro-justification, Yakumono punctuation squeezing, 0.22em Pangu spacing,
 * unbreakable pairs, 4-tier illustration pagination, and two-column landscape spread.
 *
 * 冻结：严禁将跨页插图拦腰截断；图注 (<figcaption>) 必须与插图绑定在同一栏/同一页。
 * Frozen: Never slice an illustration across pages; bind <figcaption> to its image box.
 */

#include "pp_typeset.h"

#include <string.h>

#include "pp_encoding.h"

/* ---- W3C CLReq 字符集分类表 / W3C CLReq Character Classes ---- */

bool pp_cjk_is_line_start_forbidden(uint32_t cp) {
    switch (cp) {
        case 0x3001U: // 、
        case 0xFF0CU: // ，
        case 0x3002U: // 。
        case 0xFF0EU: // ．
        case 0xFF01U: // ！
        case 0xFF1FU: // ？
        case 0xFF1BU: // ；
        case 0xFF1AU: // ：
        case 0xFF09U: // ）
        case 0xFF3DU: // ］
        case 0xFF5DU: // ｝
        case 0x3009U: // 〉
        case 0x300BU: // 》
        case 0x300DU: // 」
        case 0x300FU: // 』
        case 0x3011U: // 】
        case 0x3015U: // 〕
        case 0x201DU: // ”
        case 0x2019U: // ’
        case 0xFF05U: // ％
        case 0x2030U: // ‰
        case 0x2014U: // —
        case 0x2026U: // …
        case ',': case '.': case '!': case '?': case ';': case ':': case ')': case ']':
            return true;
        default:
            return false;
    }
}

bool pp_cjk_is_line_end_forbidden(uint32_t cp) {
    switch (cp) {
        case 0xFF08U: // （
        case 0xFF3BU: // ［
        case 0xFF5BU: // ｛
        case 0x3008U: // 〈
        case 0x300AU: // 《
        case 0x300CU: // 「
        case 0x300EU: // 『
        case 0x3010U: // 【
        case 0x3014U: // 〔
        case 0x201CU: // “
        case 0x2018U: // ‘
        case 0xFFE5U: // ￥
        case '(': case '[':
            return true;
        default:
            return false;
    }
}

bool pp_cjk_is_open_punct(uint32_t cp) {
    switch (cp) {
        case 0x201CU: case 0x2018U: case 0xFF08U: case 0x300AU:
        case 0x300CU: case 0x300EU: case 0x3010U: case 0x3014U: case 0x3008U:
            return true;
        default:
            return false;
    }
}

bool pp_cjk_is_close_punct(uint32_t cp) {
    switch (cp) {
        case 0x3001U: case 0xFF0CU: case 0x3002U: case 0xFF0EU:
        case 0xFF01U: case 0xFF1FU: case 0xFF1BU: case 0xFF1AU:
        case 0x201DU: case 0x2019U: case 0xFF09U: case 0x300BU:
        case 0x300DU: case 0x300FU: case 0x3011U: case 0x3015U: case 0x3009U:
            return true;
        default:
            return false;
    }
}

static bool is_cjk_ideograph(uint32_t cp) {
    return (cp >= 0x4E00U && cp <= 0x9FFFU) ||
           (cp >= 0x3400U && cp <= 0x4DBFU) ||
           (cp >= 0xF900U && cp <= 0xFAFFU);
}

static bool is_ascii_alnum(uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9');
}

bool pp_cjk_needs_pangu_space(uint32_t prev_cp, uint32_t next_cp) {
    return (is_cjk_ideograph(prev_cp) && is_ascii_alnum(next_cp)) ||
           (is_ascii_alnum(prev_cp) && is_cjk_ideograph(next_cp));
}

static bool is_sentence_end_punct(uint32_t cp) {
    switch (cp) {
        case 0x3002U: case 0xFF01U: case 0xFF1FU: case 0x2026U:
        case 0x201DU: case 0x300DU: case 0x300FU: case 0x300BU:
        case 0xFF1AU: case 0xFF1BU:
        case '.': case '!': case '?': case '"': case ':':
            return true;
        default:
            return false;
    }
}

bool pp_cjk_should_unwrap_hard_break(uint32_t last_cp, uint32_t next_first_cp, int line_char_len) {
    if (line_char_len < 28 || line_char_len > 45) return false;
    if (is_sentence_end_punct(last_cp)) return false;
    // 若下一行以全角空格或缩进空格开头，说明是真实新自然段，不合并！
    // Do not unwrap if the next line begins with paragraph indentation whitespace.
    if (next_first_cp == 0x3000U || next_first_cp == ' ' || next_first_cp == '\t' || next_first_cp == 0) {
        return false;
    }
    return true;
}

static bool is_leading_ws(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\r' || cp == 0x3000U || cp == 0xFEFFU;
}

static bool is_atomic_pair(uint32_t a, uint32_t b) {
    return (a == 0x2014U && b == 0x2014U) || (a == 0x2026U && b == 0x2026U);
}

/* ---- 单行排版缓冲与回溯挤压器 / Single-Line Composer & Kinsoku Resolver ---- */

#define MAX_LINE_ITEMS 160

typedef struct {
    uint32_t cp;
    uint32_t byte_off;
    uint32_t blk_cp_idx;
    int16_t  adv;
    int16_t  pre_gap;
    int16_t  trimmed_prev;         ///< 入行时从前项扣除的挤压宽度，回溯时精确还原 / Prev advance trim for backtrack undo
    int8_t   draw_dx;
    int8_t   fn_id;                ///< >= 0 表示属于某脚注角标 / >=0 if part of footnote marker
} line_item_t;

static int find_fn_for_cp(const pp_rich_block_t *blk, uint32_t cp_idx) {
    if (!blk || !blk->fn_refs) return -1;
    for (uint8_t i = 0; i < blk->fn_ref_count; ++i) {
        uint32_t s = blk->fn_refs[i].char_index;
        uint32_t e = s + blk->fn_refs[i].char_len;
        if (cp_idx >= s && cp_idx < e) return (int)blk->fn_refs[i].footnote_id;
    }
    return -1;
}

static bool all_leading_ws(const uint32_t *cps, uint32_t limit) {
    for (uint32_t k = 0; k < limit; ++k) {
        if (!is_leading_ws(cps[k])) return false;
    }
    return true;
}

static void rebuild_footnote_hitbox(pp_placed_footnote_t *fn) {
    int bx = fn->visual_rect.x;
    int by = fn->visual_rect.y;
    int bw = fn->visual_rect.w;
    int bh = fn->visual_rect.h;
    if (bw < PP_FOOTNOTE_MIN_HIT) {
        bx -= (PP_FOOTNOTE_MIN_HIT - bw) / 2;
        bw = PP_FOOTNOTE_MIN_HIT;
    }
    if (bh < PP_FOOTNOTE_MIN_HIT) {
        by -= (PP_FOOTNOTE_MIN_HIT - bh) / 2;
        bh = PP_FOOTNOTE_MIN_HIT;
    }
    fn->hitbox = (pp_rect_t){ (int16_t)bx, (int16_t)by, (int16_t)bw, (int16_t)bh };
}

static void emit_footnote_hitbox(pp_typeset_page_t *page, uint8_t fn_id,
                                 int x0, int y0, int w, int h) {
    // 视觉外框 visual_rect 仅精确包络角标字符本身（杜绝下划线左溢覆盖前字），触控 hitbox 独立居中外扩。
    // Keep visual_rect tightly bounded to the marker glyphs (preventing left underline overhang)
    // while computing an independently centered >=56x56px touch hitbox.
    for (uint8_t i = 0; i < page->footnote_count; ++i) {
        pp_placed_footnote_t *fn = &page->footnotes[i];
        if (fn->footnote_id == fn_id &&
            y0 >= fn->visual_rect.y - 12 &&
            y0 <= fn->visual_rect.y + fn->visual_rect.h + 12) {
            int new_l = x0 < fn->visual_rect.x ? x0 : fn->visual_rect.x;
            int old_r = fn->visual_rect.x + fn->visual_rect.w;
            int new_r = (x0 + w) > old_r ? (x0 + w) : old_r;
            int new_t = y0 < fn->visual_rect.y ? y0 : fn->visual_rect.y;
            int old_b = fn->visual_rect.y + fn->visual_rect.h;
            int new_b = (y0 + h) > old_b ? (y0 + h) : old_b;
            fn->visual_rect = (pp_rect_t){
                (int16_t)new_l, (int16_t)new_t,
                (int16_t)(new_r - new_l), (int16_t)(new_b - new_t)
            };
            rebuild_footnote_hitbox(fn);
            return;
        }
    }
    if (page->footnote_count >= PP_PAGE_MAX_FOOTNOTES) return;
    pp_placed_footnote_t *fn = &page->footnotes[page->footnote_count++];
    fn->footnote_id = fn_id;
    fn->visual_rect = (pp_rect_t){ (int16_t)x0, (int16_t)y0, (int16_t)w, (int16_t)h };
    rebuild_footnote_hitbox(fn);
}

bool pp_typeset_layout_page(const pp_rich_block_t *blocks, size_t block_count,
                            uint16_t start_blk, uint32_t start_cp,
                            uint16_t canvas_w, uint16_t canvas_h,
                            const pp_config_t *cfg,
                            pp_typeset_page_t *out_page) {
    if (!blocks || !cfg || !out_page || start_blk >= block_count) return false;
    memset(out_page, 0, sizeof(*out_page));

    const bool is_landscape = (canvas_w > canvas_h);
    const bool use_two_col  = is_landscape && cfg->landscape_two_column;
    const int  footer_h     = cfg->style.show_footer ? 58 : 8;
    const int  margin_h     = cfg->style.margin_h_px;
    const int  margin_v     = is_landscape ? 24 : cfg->style.margin_v_px;
    const int  body_top     = margin_v;
    const int  body_bottom  = (int)canvas_h - footer_h - 6;
    const int  max_col_h    = body_bottom - body_top;
    if (max_col_h < 60) return false;

    const int col_gutter = 48;
    const int num_cols   = use_two_col ? 2 : 1;
    const int col_w      = use_two_col
        ? ((int)canvas_w - margin_h * 2 - col_gutter) / 2
        : ((int)canvas_w - margin_h * 2);
    if (col_w < 120) return false;

    if (use_two_col) {
        out_page->two_column_active = true;
        out_page->spine_x  = (int16_t)(canvas_w / 2);
        out_page->spine_y0 = (int16_t)(body_top + 4);
        out_page->spine_y1 = (int16_t)(body_bottom - 4);
    }

    const bool do_kinsoku = (cfg->cjk_enhance_mode != PP_CJK_RAW_ORIGINAL) && cfg->style.cjk_kinsoku;
    const bool do_squeeze = (cfg->cjk_enhance_mode == PP_CJK_FULL_ENHANCE) && cfg->style.yakumono_squeeze;
    const bool do_pangu   = (cfg->cjk_enhance_mode == PP_CJK_FULL_ENHANCE) && cfg->style.pangu_auto_space;
    const bool clean_ws   = (cfg->cjk_enhance_mode != PP_CJK_RAW_ORIGINAL);

    out_page->start_block_idx   = start_blk;
    out_page->start_cp_in_block = start_cp;
    out_page->start_offset      = (blocks[start_blk].cp_byte_offsets && start_cp < blocks[start_blk].cp_count)
        ? blocks[start_blk].cp_byte_offsets[start_cp]
        : blocks[start_blk].src_offset;

    uint16_t b_idx = start_blk;
    uint32_t c_idx = start_cp;
    bool recorded_first_glyph_offset = false;

    for (int col = 0; col < num_cols && b_idx < block_count; ++col) {
        const int col_x = margin_h + col * (col_w + col_gutter);
        int cur_y = body_top;

        while (b_idx < block_count) {
            const pp_rich_block_t *blk = &blocks[b_idx];

            // 1. 水平分割线块 / Horizontal rule block
            if (blk->kind == PP_BLK_HR) {
                if (cur_y + 28 > body_bottom &&
                    (out_page->glyph_count > 0 || out_page->image_count > 0 || out_page->rule_count > 0)) {
                    break; // 推至下一栏或下一页 / Defer to next column/page
                }
                if (out_page->rule_count < PP_PAGE_MAX_RULES) {
                    out_page->rules[out_page->rule_count++] = (pp_rect_t){
                        (int16_t)(col_x + col_w / 6), (int16_t)(cur_y + 12),
                        (int16_t)((col_w * 2) / 3), 1
                    };
                }
                cur_y += 28;
                b_idx++;
                c_idx = 0;
                continue;
            }

            // 2. 四级自适应插图块（绝不腰斩跨页，图注强制同页） / 4-Tier Adaptive Figure Block
            if (blk->kind == PP_BLK_IMAGE) {
                // 横屏双栏遇全幅插画：若当前页已有内容（左栏已有字或已到右栏）则推迟至下一页独页显示，
                // 若在页首排入则关闭双栏与中缝线并独占整页，防止右栏文字覆盖全幅插图！
                // Full-bleed figures in 2-col landscape: defer to next page if page is non-empty;
                // otherwise disable two_column_active and occupy the entire spread exclusively.
                if (use_two_col && blk->img_full_bleed) {
                    if (col == 1 || out_page->glyph_count > 0 || out_page->image_count > 0 || out_page->rule_count > 0) {
                        break;
                    }
                }
                uint16_t src_w = blk->img_src_w ? blk->img_src_w : 400;
                uint16_t src_h = blk->img_src_h ? blk->img_src_h : 240;
                int cap_h = blk->figcaption[0] ? 30 : 0;
                int avail_w = blk->img_full_bleed ? ((int)canvas_w - margin_h * 2) : col_w;
                int max_fig_h = max_col_h - cap_h - 12;
                if (max_fig_h < 48) max_fig_h = 48;

                uint32_t dst_w = src_w, dst_h = src_h;
                if (blk->img_full_bleed && dst_w < (uint32_t)avail_w) {
                    dst_h = (dst_h * (uint32_t)avail_w) / dst_w;
                    dst_w = (uint32_t)avail_w;
                }
                if (dst_w > (uint32_t)avail_w) {
                    dst_h = (dst_h * (uint32_t)avail_w + dst_w / 2) / dst_w;
                    dst_w = (uint32_t)avail_w;
                }
                if (dst_h > (uint32_t)max_fig_h) {
                    dst_w = (dst_w * (uint32_t)max_fig_h + dst_h / 2) / dst_h;
                    dst_h = (uint32_t)max_fig_h;
                }
                if (dst_w < 24) dst_w = 24;
                if (dst_h < 24) dst_h = 24;

                int total_fig_h = (int)dst_h + cap_h + 14;
                // 若当前栏剩余高度不足以完整放下插图+图注，且本栏已有内容 -> 完整推入下一栏/下一页页首！
                // Push entire figure + caption to next column/page if remaining space cannot fit it whole!
                if (cur_y + total_fig_h > body_bottom && cur_y > body_top) {
                    break;
                }
                if (out_page->image_count >= PP_PAGE_MAX_IMAGES) {
                    break;
                }

                pp_placed_image_t *pimg = &out_page->images[out_page->image_count++];
                int box_x = blk->img_full_bleed ? margin_h : col_x;
                int box_w = blk->img_full_bleed ? avail_w : col_w;
                pimg->x = (int16_t)(box_x + (box_w - (int)dst_w) / 2);
                pimg->y = (int16_t)(cur_y + 4);
                pimg->w = (uint16_t)dst_w;
                pimg->h = (uint16_t)dst_h;
                pimg->zip_entry_idx = blk->img_entry_idx;
                strncpy(pimg->caption, blk->figcaption, sizeof(pimg->caption) - 1);
                pimg->caption_y = (int16_t)(pimg->y + (int)dst_h + 6);

                if (cfg->epub_image_mode == PP_EPUB_IMG_AUTO_GRAY16) {
                    out_page->has_grayscale_img = true;
                }
                cur_y += total_fig_h;
                b_idx++;
                c_idx = 0;
                if (use_two_col && blk->img_full_bleed) {
                    out_page->two_column_active = false;
                    col = num_cols; // 终止外层双栏循环，避免右栏覆盖全幅插图 / End spread loop
                    break;
                }
                continue;
            }

            // 3. 标题 / 正文段落 / 引用块逐行排版 / Text Block Line-by-Line Composition
            const bool is_heading = (blk->kind == PP_BLK_HEADING);
            const bool is_quote   = (blk->kind == PP_BLK_QUOTE);
            const pp_font_role_t role = is_heading ? PP_FONT_ROLE_HEADING : PP_FONT_ROLE_BODY;
            uint8_t fsize = cfg->style.font_size_px;
            if (is_heading) {
                int hsz = ((int)fsize * 124 + 50) / 100;
                if (hsz > 76) hsz = 76;
                fsize = (uint8_t)hsz;
            }
            const int line_h = is_heading
                ? (((int)fsize * 145 + 50) / 100)
                : (((int)fsize * (int)cfg->style.line_height_x100 + 50) / 100);
            const int para_gap = is_heading
                ? ((int)fsize / 2)
                : (((int)fsize * (int)cfg->style.para_spacing_x100 + 50) / 100);
            const int quote_inset = is_quote ? (int)fsize : 0;
            const int line_x0     = col_x + quote_inset;
            const int line_max_w  = col_w - quote_inset * 2;

            if (c_idx == 0 && is_heading && cur_y > body_top) {
                cur_y += (int)fsize / 3;
            }

            // 段首清洗野生空白符。/ Strip messy leading spaces at paragraph start.
            if (c_idx == 0 && clean_ws) {
                while (c_idx < blk->cp_count && is_leading_ws(blk->codepoints[c_idx])) {
                    c_idx++;
                }
            }
            if (c_idx >= blk->cp_count) {
                cur_y += para_gap;
                b_idx++;
                c_idx = 0;
                continue;
            }

            bool column_full = false;
            while (c_idx < blk->cp_count) {
                if (cur_y + line_h > body_bottom) {
                    column_full = true;
                    break;
                }
                if (out_page->glyph_count >= PP_PAGE_MAX_GLYPHS) {
                    column_full = true;
                    break;
                }

                // 跳过软折行后的普通前导空格（非段首）。/ Skip spaces after soft line wrap.
                if (c_idx > 0) {
                    while (c_idx < blk->cp_count && blk->codepoints[c_idx] == ' ') {
                        c_idx++;
                    }
                    if (c_idx >= blk->cp_count) break;
                }

                const bool is_first_line = (c_idx == 0) ||
                    (clean_ws && all_leading_ws(blk->codepoints, c_idx));

                int indent_px = (!is_heading && !is_quote && is_first_line && cfg->style.first_line_indent_2em)
                    ? (2 * (int)fsize)
                    : 0;

                static line_item_t items[MAX_LINE_ITEMS];
                int n_items = 0;
                int used_w  = indent_px;
                uint32_t scan = c_idx;

                while (scan < blk->cp_count && n_items < MAX_LINE_ITEMS) {
                    uint32_t cp = blk->codepoints[scan];
                    if (cp == '\n') {
                        scan++;
                        break;
                    }
                    if (cp == '\r') {
                        scan++;
                        continue;
                    }

                    int fn_id = find_fn_for_cp(blk, scan);
                    uint8_t item_sz = (fn_id >= 0) ? (uint8_t)((fsize * 78 + 50) / 100) : fsize;
                    if (item_sz < 16) item_sz = 16;

                    int adv = pp_font_measure_advance(role, item_sz, cp);
                    int pre_gap = (n_items > 0) ? cfg->style.letter_spacing_px : 0;
                    int draw_dx = 0;
                    int trim_prev = 0;

                    // 规则 3：行首/段首开标点左半侧留白裁切 38%，视觉左对齐。
                    // Rule 3a: Trim 38% left bearing of line-initial fullwidth opening punctuation.
                    if (do_squeeze && n_items == 0 && pp_cjk_is_open_punct(cp)) {
                        int trim = (adv * 38) / 100;
                        draw_dx = -trim;
                        adv -= trim;
                    } else if (n_items > 0) {
                        uint32_t prev_cp = items[n_items - 1].cp;
                        // 规则 3b：闭标点 + 开标点相邻（如 ，“ / 。” / 》：）双侧挤压（先试算，确认入行再落盘）。
                        // Rule 3b: Adjacent close + open punctuation squeezing (commit trim_prev only if cp fits).
                        if (do_squeeze && pp_cjk_is_close_punct(prev_cp) && pp_cjk_is_open_punct(cp)) {
                            trim_prev = (items[n_items - 1].adv * 42) / 100;
                            int trim_cur = (adv * 32) / 100;
                            draw_dx = -trim_cur;
                            adv -= trim_cur;
                        } else if (do_squeeze && pp_cjk_is_close_punct(prev_cp) && pp_cjk_is_close_punct(cp)) {
                            // 规则 3c：闭标点 + 闭标点相邻（如 。” / ）》）中间留白裁切 42%。
                            // Rule 3c: Adjacent close + close punctuation squeezing.
                            trim_prev = (items[n_items - 1].adv * 42) / 100;
                        } else if (do_squeeze && pp_cjk_is_open_punct(prev_cp) && pp_cjk_is_open_punct(cp)) {
                            // 规则 3d：开标点 + 开标点相邻（如 “《 / （《）左留白裁切 38%。
                            // Rule 3d: Adjacent open + open punctuation squeezing.
                            int trim_cur = (adv * 38) / 100;
                            draw_dx = -trim_cur;
                            adv -= trim_cur;
                        } else if (do_pangu && fn_id < 0 && items[n_items - 1].fn_id < 0 &&
                                   pp_cjk_needs_pangu_space(prev_cp, cp)) {
                            // 规则 4：中西文与数字间自动补 0.22em 盘古呼吸微间距。
                            // Rule 4: Automatic 0.22em Pangu breathing space between CJK and ASCII alnum.
                            pre_gap += ((int)fsize * 22 + 50) / 100;
                        }
                    }

                    if (used_w - trim_prev + pre_gap + adv > line_max_w && n_items > 0) {
                        // 行尾避头点优先尝试半宽挤压悬挂（最多压缩 40% 塞入本行末尾）。
                        // Try hanging/squeezing a line-start-forbidden punctuation mark at line end first.
                        if (do_kinsoku && pp_cjk_is_line_start_forbidden(cp)) {
                            int squeezed_adv = (adv * 60) / 100;
                            if (used_w - trim_prev + pre_gap + squeezed_adv <= line_max_w + (int)fsize / 4) {
                                if (trim_prev > 0) {
                                    items[n_items - 1].adv = (int16_t)(items[n_items - 1].adv - trim_prev);
                                    used_w -= trim_prev;
                                }
                                items[n_items++] = (line_item_t){
                                    .cp = cp,
                                    .byte_off = blk->cp_byte_offsets ? blk->cp_byte_offsets[scan] : blk->src_offset,
                                    .blk_cp_idx = scan,
                                    .adv = (int16_t)squeezed_adv,
                                    .pre_gap = (int16_t)pre_gap,
                                    .trimmed_prev = (int16_t)trim_prev,
                                    .draw_dx = (int8_t)draw_dx,
                                    .fn_id = (int8_t)fn_id,
                                };
                                used_w += pre_gap + squeezed_adv;
                                scan++;
                                break;
                            }
                        }
                        break;
                    }

                    if (trim_prev > 0 && n_items > 0) {
                        items[n_items - 1].adv = (int16_t)(items[n_items - 1].adv - trim_prev);
                        used_w -= trim_prev;
                    }
                    items[n_items++] = (line_item_t){
                        .cp = cp,
                        .byte_off = blk->cp_byte_offsets ? blk->cp_byte_offsets[scan] : blk->src_offset,
                        .blk_cp_idx = scan,
                        .adv = (int16_t)adv,
                        .pre_gap = (int16_t)pre_gap,
                        .trimmed_prev = (int16_t)trim_prev,
                        .draw_dx = (int8_t)draw_dx,
                        .fn_id = (int8_t)fn_id,
                    };
                    used_w += pre_gap + adv;
                    scan++;
                }

                // 若该行因软折行中断（尚未到达段尾或硬换行），执行避头尾回溯、原子对与英文整词折行检查。
                // Apply backtracking for Kinsoku, atomic ——/…… pairs, and English word boundaries on soft wraps.
                bool hard_break = (scan >= blk->cp_count) || (scan > 0 && blk->codepoints[scan - 1] == '\n');
                if (!hard_break && n_items > 2) {
                    uint32_t next_cp = blk->codepoints[scan];

                    // A. 英文单词不拆词（回退至上一个非字母数字边界）。
                    // A. Keep ASCII words intact when narrower than half a line.
                    if (is_ascii_alnum(items[n_items - 1].cp) && is_ascii_alnum(next_cp)) {
                        int k = n_items - 1;
                        while (k > 0 && is_ascii_alnum(items[k - 1].cp)) k--;
                        if (k > 0 && (n_items - k) <= 18) {
                            for (int r = n_items - 1; r >= k; --r) {
                                used_w -= (items[r].pre_gap + items[r].adv);
                                if (r > 0 && items[r].trimmed_prev > 0) {
                                    items[r - 1].adv = (int16_t)(items[r - 1].adv + items[r].trimmed_prev);
                                    used_w += items[r].trimmed_prev;
                                }
                            }
                            scan = items[k].blk_cp_idx;
                            n_items = k;
                            next_cp = blk->codepoints[scan];
                        }
                    }

                    // B. 破折号 —— 与省略号 …… 原子保连不跨行折断。
                    // B. Keep paired —— (U+2014) and …… (U+2026) together.
                    if (n_items > 1 && is_atomic_pair(items[n_items - 1].cp, next_cp)) {
                        n_items--;
                        used_w -= (items[n_items].pre_gap + items[n_items].adv);
                        if (n_items > 0 && items[n_items].trimmed_prev > 0) {
                            items[n_items - 1].adv = (int16_t)(items[n_items - 1].adv + items[n_items].trimmed_prev);
                            used_w += items[n_items].trimmed_prev;
                        }
                        scan = items[n_items].blk_cp_idx;
                        next_cp = blk->codepoints[scan];
                    }

                    // C. 避尾禁则（行末不能留左引号/左书名号）与避头禁则（下首不能是句逗右引号）。
                    // C. Kinsoku Shori backtracking for line-end and line-start forbidden punctuation.
                    if (do_kinsoku) {
                        int backtrack_guard = 0;
                        while (n_items > 2 && backtrack_guard < 3 &&
                               (pp_cjk_is_line_end_forbidden(items[n_items - 1].cp) ||
                                pp_cjk_is_line_start_forbidden(next_cp))) {
                            n_items--;
                            used_w -= (items[n_items].pre_gap + items[n_items].adv);
                            if (n_items > 0 && items[n_items].trimmed_prev > 0) {
                                items[n_items - 1].adv = (int16_t)(items[n_items - 1].adv + items[n_items].trimmed_prev);
                                used_w += items[n_items].trimmed_prev;
                            }
                            scan = items[n_items].blk_cp_idx;
                            next_cp = blk->codepoints[scan];
                            backtrack_guard++;
                        }
                        // D. 避头尾回退后复核英文单词完整与 ——/…… 原子对，避免 "fox。" 拆成 "fo / x。"。
                        // D. Re-check ASCII word & atomic pair integrity after Kinsoku pops (e.g. "fox。").
                        if (n_items > 1 && is_ascii_alnum(items[n_items - 1].cp) && is_ascii_alnum(next_cp)) {
                            int k = n_items - 1;
                            while (k > 0 && is_ascii_alnum(items[k - 1].cp)) k--;
                            if (k > 0 && (n_items - k) <= 18) {
                                for (int r = n_items - 1; r >= k; --r) {
                                    used_w -= (items[r].pre_gap + items[r].adv);
                                    if (r > 0 && items[r].trimmed_prev > 0) {
                                        items[r - 1].adv = (int16_t)(items[r - 1].adv + items[r].trimmed_prev);
                                        used_w += items[r].trimmed_prev;
                                    }
                                }
                                scan = items[k].blk_cp_idx;
                                n_items = k;
                                next_cp = blk->codepoints[scan];
                            }
                        }
                        if (n_items > 1 && is_atomic_pair(items[n_items - 1].cp, next_cp)) {
                            n_items--;
                            used_w -= (items[n_items].pre_gap + items[n_items].adv);
                            if (n_items > 0 && items[n_items].trimmed_prev > 0) {
                                items[n_items - 1].adv = (int16_t)(items[n_items - 1].adv + items[n_items].trimmed_prev);
                                used_w += items[n_items].trimmed_prev;
                            }
                            scan = items[n_items].blk_cp_idx;
                            next_cp = blk->codepoints[scan];
                        }
                    }
                }

                // 若本行实际字数超出单页剩余字形槽（且本页已排入至少 1 字），完整留给下一页避免截断。
                // Defer the whole line to the next page if it exceeds remaining page glyph capacity.
                if (out_page->glyph_count + (uint16_t)n_items > PP_PAGE_MAX_GLYPHS &&
                    out_page->glyph_count > 0) {
                    column_full = true;
                    break;
                }

                // 软折行时将剩余空白（<= 2.2em）均匀微调分摊到字间距，使右边缘如刀裁般齐整！
                // Micro-justify soft-wrapped lines by distributing residual slack evenly across gaps.
                int slack = (!hard_break && n_items > 4) ? (line_max_w - used_w) : 0;
                if (slack < 0 || slack > (int)fsize * 2 + 8) slack = 0;
                int gaps = n_items - 1;

                int pen_x = line_x0 + indent_px;
                int extra_acc = 0;
                for (int i = 0; i < n_items; ++i) {
                    if (i > 0) {
                        int add = items[i].pre_gap;
                        if (slack > 0 && gaps > 0) {
                            extra_acc += slack;
                            int step = extra_acc / gaps;
                            extra_acc %= gaps;
                            add += step;
                        }
                        pen_x += add;
                    }

                    if (!recorded_first_glyph_offset) {
                        out_page->start_offset = items[i].byte_off;
                        recorded_first_glyph_offset = true;
                    }

                    uint8_t item_sz = (items[i].fn_id >= 0) ? (uint8_t)((fsize * 78 + 50) / 100) : fsize;
                    if (item_sz < 16) item_sz = 16;
                    int item_y = (items[i].fn_id >= 0) ? (cur_y - 3) : cur_y;

                    if (out_page->glyph_count < PP_PAGE_MAX_GLYPHS) {
                        out_page->glyphs[out_page->glyph_count++] = (pp_placed_glyph_t){
                            .codepoint    = items[i].cp,
                            .byte_offset  = items[i].byte_off,
                            .x            = (int16_t)pen_x,
                            .y_top        = (int16_t)item_y,
                            .font_size_px = item_sz,
                            .advance_w    = (uint8_t)(items[i].adv > 0 ? items[i].adv : 1),
                            .line_h       = (uint8_t)line_h,
                            .role         = (uint8_t)role,
                            .draw_dx      = items[i].draw_dx,
                            .flags        = (uint8_t)((is_first_line && i == 0) ? PP_GLYPH_FLAG_PARA_START : 0U),
                        };
                    }

                    if (items[i].fn_id >= 0) {
                        int vis_x = pen_x + items[i].draw_dx;
                        emit_footnote_hitbox(out_page, (uint8_t)items[i].fn_id,
                                             vis_x, item_y, items[i].adv, item_sz);
                    }
                    pen_x += items[i].adv;
                }

                cur_y += line_h;
                c_idx = scan;
            }

            if (column_full) {
                break;
            }
            cur_y += para_gap;
            b_idx++;
            c_idx = 0;
        }
    }

    out_page->next_block_idx   = b_idx;
    out_page->next_cp_in_block = c_idx;
    out_page->has_more         = (b_idx < block_count);
    if (b_idx < block_count) {
        const pp_rich_block_t *nb = &blocks[b_idx];
        out_page->next_offset = (nb->cp_byte_offsets && c_idx < nb->cp_count)
            ? nb->cp_byte_offsets[c_idx]
            : nb->src_offset;
    } else if (block_count > 0) {
        const pp_rich_block_t *lb = &blocks[block_count - 1];
        if (lb->src_end_offset > lb->src_offset) {
            out_page->next_offset = lb->src_end_offset;
        } else if (lb->cp_byte_offsets && lb->cp_count > 0) {
            out_page->next_offset = lb->cp_byte_offsets[lb->cp_count - 1] + 1U;
        } else {
            out_page->next_offset = lb->src_offset;
        }
    }
    return true;
}

void pp_typeset_render_page_ex(pp_canvas_t *c, const pp_typeset_page_t *page,
                               const pp_config_t *cfg,
                               int hl_glyph_start, int hl_glyph_end,
                               const uint8_t *underlined_mask,
                               pp_image_fetch_fn img_fetcher, void *img_ctx) {
    if (!c || !page || !cfg) return;

    if (page->two_column_active) {
        pp_canvas_vline(c, page->spine_x, page->spine_y0,
                        page->spine_y1 - page->spine_y0, PP_GRAY_LIGHT);
    }

    for (uint8_t i = 0; i < page->rule_count; ++i) {
        pp_canvas_fill_rect(c, page->rules[i].x, page->rules[i].y,
                            page->rules[i].w, page->rules[i].h, PP_GRAY_LIGHT);
    }

    // 渲染页面内嵌插图与绑定图注。/ Render figures and bound <figcaption> labels.
    for (uint8_t i = 0; i < page->image_count; ++i) {
        const pp_placed_image_t *im = &page->images[i];
        bool drawn = false;
        if (cfg->epub_image_mode != PP_EPUB_IMG_PLACEHOLDER && img_fetcher) {
            pp_decoded_image_t dec;
            bool bin_only = (cfg->epub_image_mode == PP_EPUB_IMG_BW_HALFTONE);
            if (img_fetcher(img_ctx, im->zip_entry_idx, im->w, im->h, bin_only, &dec) &&
                dec.pixels_4bpp) {
                int ix = im->x + ((int)im->w - (int)dec.width) / 2;
                int iy = im->y + ((int)im->h - (int)dec.height) / 2;
                pp_canvas_blit_4bpp(c, ix, iy, dec.pixels_4bpp, dec.width, dec.height);
                pp_canvas_stroke_rect(c, ix - 1, iy - 1, dec.width + 2, dec.height + 2, 1, PP_GRAY_DARK);
                drawn = true;
            }
        }
        if (!drawn) {
            pp_canvas_fill_rect(c, im->x, im->y, im->w, im->h, PP_GRAY_PAPER_TINT);
            pp_canvas_stroke_rect(c, im->x, im->y, im->w, im->h, 1, PP_GRAY_BLACK);
            const char *ph = "[ 插图 · 轻触打开横屏高清视图 ]";
            int pw = pp_font_measure_utf8(PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, ph);
            int max_ph_w = (int)im->w - 16;
            if (max_ph_w < 16) max_ph_w = 16;
            int ph_x = (pw <= max_ph_w) ? (im->x + ((int)im->w - pw) / 2) : (im->x + 8);
            pp_font_draw_utf8(c, PP_FONT_ROLE_UI_FIXED, PP_UI_PX_BADGE, 0, 2, PP_GRAY_DARK,
                              ph_x, im->y + ((int)im->h - PP_UI_PX_BADGE) / 2,
                              max_ph_w, ph);
        }
        if (im->caption[0]) {
            int max_cap_w = page->two_column_active ? (int)im->w : (c->width - (int)cfg->style.margin_h_px * 2);
            if (max_cap_w < (int)im->w) max_cap_w = (int)im->w;
            int cap_left = page->two_column_active ? (int)im->x : (int)cfg->style.margin_h_px;
            int cw = pp_font_measure_utf8(PP_FONT_ROLE_BODY, PP_UI_PX_FOOTER, im->caption);
            int cx = cw < max_cap_w ? (cap_left + (max_cap_w - cw) / 2) : cap_left;
            pp_font_draw_utf8(c, PP_FONT_ROLE_BODY, PP_UI_PX_FOOTER, 0, 2,
                              PP_GRAY_DARK, cx, im->caption_y, max_cap_w, im->caption);
        }
    }

    // 渲染所有已定位字形（含已摘录下划线回显与选中句/词反色高亮块）。
    // Render positioned glyphs, saved-excerpt underlines, and active selection highlights.
    uint8_t cached_role = 0xFFU;
    uint8_t cached_sz   = 0;
    int     cached_asc  = 0;
    int     dirty_x0 = c->width, dirty_y0 = c->height, dirty_x1 = 0, dirty_y1 = 0;

    for (uint16_t i = 0; i < page->glyph_count; ++i) {
        const pp_placed_glyph_t *pg = &page->glyphs[i];
        bool selected = (hl_glyph_start >= 0 && (int)i >= hl_glyph_start && (int)i < hl_glyph_end);
        if (selected) {
            pp_canvas_fill_rect(c, pg->x - 1, pg->y_top - 1,
                                pg->advance_w + 2, pg->font_size_px + 4, PP_GRAY_BLACK);
        } else if (underlined_mask && underlined_mask[i]) {
            int uy = pg->y_top + pg->font_size_px + 3;
            pp_canvas_fill_rect(c, pg->x, uy, pg->advance_w + 1, 2, PP_GRAY_DARK);
        }

        pp_glyph_t g;
        if (pp_font_get_glyph((pp_font_role_t)pg->role, pg->font_size_px,
                              cfg->style.weight_level, cfg->style.contrast_mode,
                              pg->codepoint, &g) && g.bitmap_4bpp) {
            if (pg->role != cached_role || pg->font_size_px != cached_sz) {
                cached_role = pg->role;
                cached_sz   = pg->font_size_px;
                cached_asc  = pp_font_get_ascent((pp_font_role_t)pg->role, pg->font_size_px);
            }
            const int gx0 = pg->x + pg->draw_dx + g.x_off;
            const int gy0 = pg->y_top + cached_asc + g.y_off;
            const int stride = (g.width + 1) / 2;

            const int rx0 = (gx0 < 0) ? -gx0 : 0;
            const int ry0 = (gy0 < 0) ? -gy0 : 0;
            const int rx1 = (gx0 + g.width > c->width) ? (c->width - gx0) : g.width;
            const int ry1 = (gy0 + g.height > c->height) ? (c->height - gy0) : g.height;
            if (rx0 >= rx1 || ry0 >= ry1) continue;

            if (gx0 + rx0 < dirty_x0) dirty_x0 = gx0 + rx0;
            if (gy0 + ry0 < dirty_y0) dirty_y0 = gy0 + ry0;
            if (gx0 + rx1 > dirty_x1) dirty_x1 = gx0 + rx1;
            if (gy0 + ry1 > dirty_y1) dirty_y1 = gy0 + ry1;

            for (int ry = ry0; ry < ry1; ++ry) {
                const uint8_t *srow = &g.bitmap_4bpp[ry * stride];
                uint8_t       *drow = &c->fb[(size_t)(gy0 + ry) * c->stride];
                for (int rx = rx0; rx < rx1; ++rx) {
                    uint8_t b = srow[rx >> 1];
                    uint8_t g4 = (rx & 1) == 0 ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0FU);
                    if (g4 == PP_GRAY_WHITE) continue;
                    int dx = gx0 + rx;
                    uint8_t *dp = &drow[dx >> 1];
                    if (selected) {
                        uint8_t inv = (uint8_t)(15U - g4);
                        if ((dx & 1) == 0) *dp = (uint8_t)((*dp & 0x0FU) | (uint8_t)(inv << 4));
                        else               *dp = (uint8_t)((*dp & 0xF0U) | inv);
                    } else if ((dx & 1) == 0) {
                        uint8_t cur = (uint8_t)(*dp >> 4);
                        if (g4 < cur) *dp = (uint8_t)((*dp & 0x0FU) | (uint8_t)(g4 << 4));
                    } else {
                        uint8_t cur = (uint8_t)(*dp & 0x0FU);
                        if (g4 < cur) *dp = (uint8_t)((*dp & 0xF0U) | g4);
                    }
                }
            }
        }
    }
    if (dirty_x1 > dirty_x0 && dirty_y1 > dirty_y0) {
        hal_display_mark_dirty((uint16_t)dirty_x0, (uint16_t)dirty_y0,
                               (uint16_t)(dirty_x1 - dirty_x0), (uint16_t)(dirty_y1 - dirty_y0));
    }

    // 为页内脚注角标绘制精确对齐的实线底边（严格以 visual_rect 为准，绝不向左溢出覆盖前文汉字）。
    // Underline inline footnote references strictly using visual_rect so it never overhangs onto prior glyphs.
    for (uint8_t i = 0; i < page->footnote_count; ++i) {
        const pp_rect_t *vr = &page->footnotes[i].visual_rect;
        int ux = vr->x + 1;
        int uw = vr->w > 2 ? (vr->w - 2) : vr->w;
        int uy = vr->y + vr->h + 2;
        if (uw > 0) {
            pp_canvas_fill_rect(c, ux, uy, uw, 2, PP_GRAY_BLACK);
        }
    }
}

void pp_typeset_render_page(pp_canvas_t *c, const pp_typeset_page_t *page,
                            const pp_config_t *cfg,
                            int hl_glyph_start, int hl_glyph_end,
                            pp_image_fetch_fn img_fetcher, void *img_ctx) {
    pp_typeset_render_page_ex(c, page, cfg, hl_glyph_start, hl_glyph_end,
                              NULL, img_fetcher, img_ctx);
}

static bool is_closing_quote_or_bracket(uint32_t cp) {
    switch (cp) {
        case 0x201DU: case 0x2019U: case 0x300DU: case 0x300FU:
        case 0x300BU: case 0x3011U: case 0xFF09U: case ')': case '"': case '\'':
            return true;
        default:
            return false;
    }
}

static bool is_sentence_stop_at(const pp_typeset_page_t *page, int idx) {
    if (idx < 0 || idx >= (int)page->glyph_count) return true;
    uint32_t cp = page->glyphs[idx].codepoint;
    switch (cp) {
        case 0x3002U: // 。
        case 0xFF01U: // ！
        case 0xFF1FU: // ？
        case 0xFF1BU: // ；
        case '!':
        case '?':
        case ';':
            return true;
        case 0x2026U: // ……（仅在第二个省略号处断句）
            return (idx + 1 >= (int)page->glyph_count || page->glyphs[idx + 1].codepoint != 0x2026U);
        case '.': {
            bool prev_digit = (idx > 0 && page->glyphs[idx - 1].codepoint >= '0' && page->glyphs[idx - 1].codepoint <= '9');
            bool next_digit = (idx + 1 < (int)page->glyph_count && page->glyphs[idx + 1].codepoint >= '0' && page->glyphs[idx + 1].codepoint <= '9');
            return !(prev_digit && next_digit);
        }
        default:
            return false;
    }
}

static bool has_para_break_between(const pp_typeset_page_t *page, int a, int b) {
    if (a < 0 || b <= a || b >= (int)page->glyph_count) return false;
    if ((page->glyphs[b].flags & PP_GLYPH_FLAG_PARA_START) != 0U) return true;
    int dy = (int)page->glyphs[b].y_top - (int)page->glyphs[a].y_top;
    int lh = (int)page->glyphs[a].line_h;
    if (dy > lh + 6) return true;
    return false;
}

bool pp_typeset_select_sentence(const pp_typeset_page_t *page, int seed_glyph,
                                int *out_start, int *out_end) {
    if (!page || page->glyph_count == 0 || !out_start || !out_end) return false;
    int n = (int)page->glyph_count;
    if (seed_glyph < 0) seed_glyph = 0;
    if (seed_glyph >= n) seed_glyph = n - 1;

    // 种子落在句末标点紧随的闭引号/右括号上时回退至句末标点，防跨引号回退选句卡死。
    // Step back onto the sentence stop if seed lands on a trailing closing quote/bracket.
    if (is_closing_quote_or_bracket(page->glyphs[seed_glyph].codepoint)) {
        int back = seed_glyph;
        while (back > 0 && !has_para_break_between(page, back - 1, back) &&
               is_closing_quote_or_bracket(page->glyphs[back].codepoint)) {
            back--;
        }
        if (is_sentence_stop_at(page, back)) {
            seed_glyph = back;
        }
    }

    int s = seed_glyph;
    while (s > 0) {
        if (has_para_break_between(page, s - 1, s)) break;
        int prev = s - 1;
        while (prev > 0 && is_closing_quote_or_bracket(page->glyphs[prev].codepoint)) prev--;
        if (is_sentence_stop_at(page, prev) && prev < seed_glyph) break;
        s--;
    }

    int e = seed_glyph;
    while (e < n) {
        if (e > seed_glyph && has_para_break_between(page, e - 1, e)) break;
        if (is_sentence_stop_at(page, e)) {
            e++;
            while (e < n && !has_para_break_between(page, e - 1, e) &&
                   is_closing_quote_or_bracket(page->glyphs[e].codepoint)) {
                e++;
            }
            break;
        }
        e++;
    }

    if (e <= s) e = (s + 1 <= n) ? (s + 1) : n;
    *out_start = s;
    *out_end   = e;
    return true;
}

bool pp_typeset_step_sentence(const pp_typeset_page_t *page,
                              int cur_start, int cur_end, int mode,
                              int *out_start, int *out_end) {
    if (!page || page->glyph_count == 0 || !out_start || !out_end) return false;
    int n = (int)page->glyph_count;
    if (cur_start < 0) cur_start = 0;
    if (cur_end <= cur_start || cur_end > n) cur_end = n;

    if (mode == 0) {
        // 选整段：向前后扩展至自然段间距边界
        int s = cur_start;
        while (s > 0 && !has_para_break_between(page, s - 1, s)) s--;
        int e = cur_end - 1;
        if (e < s) e = s;
        while (e + 1 < n && !has_para_break_between(page, e, e + 1)) e++;
        *out_start = s;
        *out_end   = e + 1;
        return true;
    }

    if (mode == -1) {
        if (cur_start <= 0) { *out_start = cur_start; *out_end = cur_end; return false; }
        return pp_typeset_select_sentence(page, cur_start - 1, out_start, out_end);
    }
    if (mode == 1) {
        if (cur_end >= n) { *out_start = cur_start; *out_end = cur_end; return false; }
        return pp_typeset_select_sentence(page, cur_end, out_start, out_end);
    }
    if (mode == -2) {
        if (cur_start <= 0) { *out_start = cur_start; *out_end = cur_end; return false; }
        int ps = 0, pe = 0;
        if (pp_typeset_select_sentence(page, cur_start - 1, &ps, &pe)) {
            *out_start = ps;
            *out_end   = cur_end;
            return true;
        }
        return false;
    }
    if (mode == 2) {
        if (cur_end >= n) { *out_start = cur_start; *out_end = cur_end; return false; }
        int ns = 0, ne = 0;
        if (pp_typeset_select_sentence(page, cur_end, &ns, &ne)) {
            *out_start = cur_start;
            *out_end   = ne;
            return true;
        }
        return false;
    }
    return false;
}

size_t pp_typeset_extract_span_text(const pp_typeset_page_t *page,
                                    int start_glyph, int end_glyph,
                                    char *out_utf8, size_t cap) {
    if (!page || !out_utf8 || cap == 0 || page->glyph_count == 0) return 0;
    if (start_glyph < 0) start_glyph = 0;
    if (end_glyph > (int)page->glyph_count) end_glyph = (int)page->glyph_count;
    if (end_glyph <= start_glyph) { out_utf8[0] = '\0'; return 0; }

    size_t pos = 0;
    for (int i = start_glyph; i < end_glyph && pos + 6 < cap; ++i) {
        if (i > start_glyph && has_para_break_between(page, i - 1, i)) {
            out_utf8[pos++] = '\n';
        }
        char tmp[4];
        size_t n = pp_utf8_encode(page->glyphs[i].codepoint, tmp);
        if (pos + n >= cap) break;
        memcpy(out_utf8 + pos, tmp, n);
        pos += n;
    }
    out_utf8[pos] = '\0';
    return pos;
}

size_t pp_typeset_extract_page_text(const pp_typeset_page_t *page, char *out_utf8, size_t cap) {
    if (!page || !out_utf8 || cap == 0) return 0;
    size_t pos = 0;
    int last_y = -1000;
    for (uint16_t i = 0; i < page->glyph_count && pos + 6 < cap; ++i) {
        if (last_y >= 0 && page->glyphs[i].y_top > last_y + (int)page->glyphs[i].line_h) {
            out_utf8[pos++] = ' ';
        }
        last_y = page->glyphs[i].y_top;
        char tmp[4];
        size_t n = pp_utf8_encode(page->glyphs[i].codepoint, tmp);
        if (pos + n >= cap) break;
        memcpy(out_utf8 + pos, tmp, n);
        pos += n;
    }
    out_utf8[pos] = '\0';
    return pos;
}

int pp_typeset_hit_glyph(const pp_typeset_page_t *page, int x, int y) {
    if (!page || page->glyph_count == 0) return -1;
    // 优先命中字形实际渲染格内，再回退至 64px 半径内最近字心（兼容 24..64px 大字号）。
    // Prefer direct glyph cell hit first, then fall back to nearest center within 64px.
    for (uint16_t i = 0; i < page->glyph_count; ++i) {
        const pp_placed_glyph_t *g = &page->glyphs[i];
        if (x >= (int)g->x - 4 && x <= (int)g->x + (int)g->advance_w + 4 &&
            y >= (int)g->y_top - 4 && y <= (int)g->y_top + (int)g->line_h + 4) {
            return (int)i;
        }
    }
    int best_idx = -1;
    int best_dist = 64 * 64;
    for (uint16_t i = 0; i < page->glyph_count; ++i) {
        const pp_placed_glyph_t *g = &page->glyphs[i];
        int cx = g->x + g->advance_w / 2;
        int cy = g->y_top + g->line_h / 2;
        int dx = x - cx;
        int dy = y - cy;
        int d2 = dx * dx + dy * dy;
        if (d2 < best_dist) {
            best_dist = d2;
            best_idx = (int)i;
        }
    }
    return best_idx;
}
