/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：8MB Octal PSRAM 静态内存预算划拨与默认版式预设初始化。
 *
 * English: One-shot 8MB Octal PSRAM static arena allocation and default
 * PicoPure typography preset initialization.
 *
 * 冻结：所有大块工作区开机一次性切分，运行期阅读翻页零 malloc/free 抖动。
 * Frozen: Carve all large workspaces once at boot; zero malloc/free churn during page turns.
 */

#include "pp_types.h"

#include <string.h>

#define KB(n) ((size_t)(n) * 1024U)

// 真机 8MB Octal PSRAM 总预算：epdiy (~1.62MB) + 逻辑画布 (0.41MB) + 内置字库 (1.08MB)
// + 静态池 (3.56MB，含 1.25MB 双区字形池) + 应用态/字码表 (~0.22MB) ≈ 6.89MB，保留 ~1.1MB 弹性余量。
// Real 8MB Octal PSRAM budget: epdiy (~1.62MB) + canvas (0.41MB) + builtin font (1.08MB)
// + static arenas (3.56MB incl. 1.25MB dual-bank glyph cache) + app/tables (~0.22MB) ~= 6.89MB.
#define PP_FONT_STREAM_BYTES   KB(1024)
#define PP_GLYPH_LRU_BYTES     KB(1280)
#define PP_CHAPTER_TEXT_BYTES  KB(512)
#define PP_EPUB_INFLATE_BYTES  KB(384)
#define PP_IMAGE_DECODE_BYTES  KB(448)

static uint8_t *s_backing_blocks[5] = { 0 };

static void free_all_backing_blocks(void) {
    for (int i = 0; i < 5; ++i) {
        if (s_backing_blocks[i]) {
            hal_psram_free(s_backing_blocks[i]);
            s_backing_blocks[i] = NULL;
        }
    }
}

bool pp_arenas_init(pp_psram_arenas_t *out) {
    if (!out) return false;
    // 若重复初始化，先释放旧的后备内存块防止泄漏。
    // Release any prior backing blocks on re-initialization to prevent memory leaks.
    free_all_backing_blocks();
    memset(out, 0, sizeof(*out));

    // 独立申请 5 个静态工作区（避免要求单个 3.56MB 连续块导致 PSRAM 碎片过早半量降级），
    // 若任意池失败则整体回退到半量安全池。
    // Allocate the 5 static arenas independently so PSRAM fragmentation doesn't force premature half-size fallback.
    static const size_t k_caps[5] = {
        PP_FONT_STREAM_BYTES,
        PP_GLYPH_LRU_BYTES,
        PP_CHAPTER_TEXT_BYTES,
        PP_EPUB_INFLATE_BYTES,
        PP_IMAGE_DECODE_BYTES,
    };
    size_t got_caps[5] = { 0 };
    bool full_ok = true;
    for (int i = 0; i < 5; ++i) {
        s_backing_blocks[i] = (uint8_t *)hal_psram_alloc(k_caps[i]);
        if (!s_backing_blocks[i]) {
            full_ok = false;
            break;
        }
        got_caps[i] = k_caps[i];
    }
    if (!full_ok) {
        free_all_backing_blocks();
        for (int i = 0; i < 5; ++i) {
            got_caps[i] = k_caps[i] / 2U;
            s_backing_blocks[i] = (uint8_t *)hal_psram_alloc(got_caps[i]);
            if (!s_backing_blocks[i]) {
                free_all_backing_blocks();
                return false;
            }
        }
    }

    out->font_stream_pool  = s_backing_blocks[0]; out->font_stream_cap  = got_caps[0];
    out->glyph_lru_pool    = s_backing_blocks[1]; out->glyph_lru_cap    = got_caps[1];
    out->chapter_text_pool = s_backing_blocks[2]; out->chapter_text_cap = got_caps[2];
    out->epub_inflate_pool = s_backing_blocks[3]; out->epub_inflate_cap = got_caps[3];
    out->image_decode_pool = s_backing_blocks[4]; out->image_decode_cap = got_caps[4];
    return true;
}

void pp_arenas_free(pp_psram_arenas_t *arenas) {
    free_all_backing_blocks();
    if (arenas) {
        memset(arenas, 0, sizeof(*arenas));
    }
}

void pp_config_set_defaults(pp_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));

    cfg->first_boot_done       = false;
    cfg->orientation           = EPD_ORIENT_0_PORTRAIT;
    cfg->landscape_two_column  = true;
    cfg->ui_follow_reader_font = false;
    cfg->epub_image_mode       = PP_EPUB_IMG_AUTO_GRAY16;
    cfg->gc16_every_n_pages    = 10;
    cfg->sleep_timeout_min     = 15;
    cfg->sleep_screen_style    = PP_SLEEP_RETAIN_PAGE;
    cfg->sleep_power_mode      = PP_SLEEP_POWER_HYBRID;
    cfg->boot_anim_enabled     = true;
    cfg->dark_mode             = false;
    cfg->gray8_fast_mode       = false;
    cfg->power_key_page_turn   = false;
    cfg->cbz_rtl_manga         = false;
    cfg->charge_led_enabled    = true;
    cfg->wifi_pin_required     = false;
    cfg->auto_rotate           = false;
    cfg->tz_offset_min         = 480;
    cfg->lib_sort_mode         = PP_LIB_SORT_STATUS;
    cfg->wallpaper_index       = 0;
    cfg->cjk_enhance_mode      = PP_CJK_FULL_ENHANCE;
    cfg->active_preset         = 0;

    cfg->style.font_file[0]          = '\0';
    cfg->style.face_index            = 0;
    cfg->style.font_size_px          = PP_BODY_FONT_DEF_PX;
    cfg->style.weight_level          = 1;
    cfg->style.contrast_mode         = 1;
    cfg->style.letter_spacing_px     = 0;
    cfg->style.line_height_x100      = 165;
    cfg->style.para_spacing_x100     = 40;
    cfg->style.first_line_indent_2em = true;
    cfg->style.cjk_kinsoku           = true;
    cfg->style.yakumono_squeeze      = true;
    cfg->style.pangu_auto_space      = true;
    cfg->style.txt_unwrap_hard_breaks= true;
    cfg->style.margin_h_px           = 36;
    cfg->style.margin_v_px           = 36;
    cfg->style.show_footer           = true;

    // 三套内置版式预设：雅宋精读 / 网文速读 / 护眼大字（围绕 44 px 297 PPI 黄金字号标定）。
    // Three built-in typography presets calibrated around 44 px on the 4.7" 297 PPI display.
    strncpy(cfg->presets[0].name, "雅宋精读", sizeof(cfg->presets[0].name) - 1);
    cfg->presets[0].font_size_px      = 42;
    cfg->presets[0].weight_level      = 1;
    cfg->presets[0].contrast_mode     = 1;
    cfg->presets[0].letter_spacing_px = 0;
    cfg->presets[0].line_height_x100  = 170;
    cfg->presets[0].para_spacing_x100 = 45;
    cfg->presets[0].margin_h_px       = 44;

    strncpy(cfg->presets[1].name, "网文速读", sizeof(cfg->presets[1].name) - 1);
    cfg->presets[1].font_size_px      = 44;
    cfg->presets[1].weight_level      = 1;
    cfg->presets[1].contrast_mode     = 3;
    cfg->presets[1].letter_spacing_px = 0;
    cfg->presets[1].line_height_x100  = 155;
    cfg->presets[1].para_spacing_x100 = 30;
    cfg->presets[1].margin_h_px       = 28;

    strncpy(cfg->presets[2].name, "护眼大字", sizeof(cfg->presets[2].name) - 1);
    cfg->presets[2].font_size_px      = 54;
    cfg->presets[2].weight_level      = 2;
    cfg->presets[2].contrast_mode     = 2;
    cfg->presets[2].letter_spacing_px = 1;
    cfg->presets[2].line_height_x100  = 175;
    cfg->presets[2].para_spacing_x100 = 50;
    cfg->presets[2].margin_h_px       = 28;
}
