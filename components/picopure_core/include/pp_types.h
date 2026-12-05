/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：墨简 (PicoPure) 全局常量、灰阶色板、8MB PSRAM 静态内存区与配置结构。
 *
 * English: PicoPure global design tokens, 4-bit palette, 8MB PSRAM static arena
 * descriptors, and persistent typography/system configuration structures.
 *
 * 冻结：全系统严格保持四主视图架构与 8MB PSRAM 一次性静态划拨，运行期杜绝碎片化小块分配。
 * Frozen: Strictly maintain the four-main-view architecture and one-shot 8MB PSRAM
 * static arena partitioning without runtime heap fragmentation.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- E-Ink 4-bit (0x0..0xF) 视觉设计色板 / 4-bit Grayscale Design Tokens ---- */
#define PP_GRAY_BLACK       0x0U   ///< 纯黑（正文、标题、选中实线框，兼容 DU） / Pure black
#define PP_GRAY_DARK        0x3U   ///< 深灰（页脚、副标题、辅助说明，墨水屏清晰易读） / Deep gray
#define PP_GRAY_MID         0x6U   ///< 中灰（图框辅助、次级角标、热力图阶梯） / Mid gray
#define PP_GRAY_LIGHT       0x9U   ///< 浅灰（1px 列表分割线、进度底槽、双栏书脊线） / Light gray
#define PP_GRAY_PAPER_TINT  0xEU   ///< 纸感微底色（置顶继续阅读卡、预览框底色） / Subtle paper tint
#define PP_GRAY_WHITE       0xFU   ///< 纯白纸底 / Pure white background

/* ---- 固定 UI 字体槽位尺寸（与正文字号硬隔离，适配 4.7" 684×1216 297 PPI） / Isolated UI Font Slots ---- */
#define PP_UI_PX_FOOTER     24     ///< 阅读页底栏、辅助元数据与提示槽位 / Reader footer & metadata slot
#define PP_UI_PX_BADGE      28     ///< 按钮、角标、设置值与顶栏状态槽位 / Button, badge & status slot
#define PP_UI_PX_MD         32     ///< 书架列表、设置项、目录项、脚注与词典正文槽位 / List & popover slot
#define PP_UI_PX_LG         38     ///< 页面主标题、置顶继续阅读大卡片书名槽位 / Header & hero slot

/* ---- 触控防误触与排版边界常量 / Touch Ergonomics & Layout Limits ---- */
#define PP_LIST_ROW_MIN_H   112    ///< 列表最小行高（防误触） / Minimum tappable row height
#define PP_BTN_MIN_W        88     ///< 按钮最小宽度 / Minimum button width
#define PP_BTN_MIN_H        76     ///< 按钮最小高度 / Minimum button height
#define PP_FOOTNOTE_MIN_HIT 56     ///< 正文内嵌脚注角标最小外扩热区 / Minimum footnote hitbox size

#define PP_BODY_FONT_MIN_PX 24     ///< 正文最小字号 / Minimum body font size
#define PP_BODY_FONT_MAX_PX 64     ///< 正文最大字号 / Maximum body font size
#define PP_BODY_FONT_DEF_PX 44     ///< 正文出厂默认字号 / Default body font size

#define PP_PRESET_COUNT     3
#define PP_MAX_PATH         256
#define PP_MAX_NAME         96

/* ---- 统一固件名称与版本标识 / Canonical Firmware Identity & Version ---- */
#define PP_FW_NAME_ZH       "墨简"
#define PP_FW_NAME_EN       "PicoPure"
#define PP_FW_NAME_FULL     "墨简 (PicoPure)"
#ifndef PP_FW_VERSION
#define PP_FW_VERSION       "v2.1.12"
#endif

/// 矩形几何结构 / Integer rectangle
typedef struct {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
} pp_rect_t;

/// 版式与排版精调参数（持久化于 config.json） / Typography & layout parameters
typedef struct {
    char     font_file[PP_MAX_NAME];   ///< /sdcard/Fonts 下字体文件名（空则用内置） / Font filename
    uint8_t  face_index;               ///< TTC 合集字面索引 / TTC face index
    uint8_t  font_size_px;             ///< 正文字号 24..64 px（默认 44 px） / Body font size in px
    uint8_t  weight_level;             ///< 合成加粗 0..3（不改 advance_x） / Synthetic bold 0..3
    uint8_t  contrast_mode;            ///< 灰阶黑度 0..3（3=纯黑二值） / Gamma/binary contrast 0..3
    int8_t   letter_spacing_px;        ///< 汉字字距 -1..+4 px / Inter-character spacing
    uint16_t line_height_x100;         ///< 行高倍率 ×100（130..215） / Line height * 100
    uint16_t para_spacing_x100;        ///< 段间距倍率 ×100（0..120） / Paragraph gap * 100
    bool     first_line_indent_2em;    ///< 段首标准两格缩进 / 2em first-line indent
    bool     cjk_kinsoku;              ///< 标点避头尾禁则 / Kinsoku Shori line-break rules
    bool     yakumono_squeeze;         ///< 连续全角标点半宽挤压 / Adjacent CJK punctuation squeezing
    bool     pangu_auto_space;         ///< 中西文/数字 0.22em 盘古微间距 / 0.22em CJK-Latin spacing
    bool     txt_unwrap_hard_breaks;   ///< 老 TXT 硬回车断行智能重接 / Heuristic hard-wrap unwrapping
    uint8_t  margin_h_px;              ///< 左右页边距（24 / 44 / 64 px） / Horizontal margin
    uint8_t  margin_v_px;              ///< 上下留白（默认 40 px） / Vertical margin
    bool     show_footer;              ///< 是否显示阅读极简底栏与 4px 进度条 / Show footer & Plato bar
} pp_reader_style_t;

/// 可覆盖保存的快捷版式预设槽位 / Customizable style preset slot
typedef struct {
    char     name[32];
    char     font_file[PP_MAX_NAME];
    uint8_t  face_index;
    uint8_t  font_size_px;
    uint8_t  weight_level;
    uint8_t  contrast_mode;
    int8_t   letter_spacing_px;
    uint16_t line_height_x100;
    uint16_t para_spacing_x100;
    uint8_t  margin_h_px;
} pp_style_preset_t;

/// EPUB 页面插图渲染策略 / EPUB inline/page image rendering policy
typedef enum {
    PP_EPUB_IMG_AUTO_GRAY16 = 0,       ///< 自动 16 灰阶抖动 + 含图页自动切 GC16 / 4bpp dither + auto GC16
    PP_EPUB_IMG_BW_HALFTONE = 1,       ///< 纯黑白阿特金森网点（保持 DU 速刷） / 1bpp Atkinson halftone (DU)
    PP_EPUB_IMG_PLACEHOLDER = 2,       ///< 仅显示插图占位框（轻触仍可看大图） / Placeholder frame only
} pp_epub_img_mode_t;

/// 休眠锁屏画面风格 / Sleep lockscreen saver style
typedef enum {
    PP_SLEEP_RETAIN_PAGE     = 0,      ///< 定格当前阅读页 + 右下休眠微标（默认） / Retain current page + badge
    PP_SLEEP_BOOK_COVER      = 1,      ///< 确定性极简中式线装书封 / Minimalist thread-bound book cover
    PP_SLEEP_POEM_SOLAR      = 2,      ///< 诗词节气静读页 / Classical poem & date card
    PP_SLEEP_CUSTOM_PNG      = 3,      ///< 定格页叠加 /Lockscreen 透明 PNG 图层 / Custom PNG overlay
    PP_SLEEP_READING_HEATMAP = 4,      ///< 26 周阅读热力图与连续打卡锁屏 / 26-week reading heatmap & streak
    PP_SLEEP_DARK_VERTICAL   = 5,      ///< 黑底竖排大字书名函套锁屏 / Dark full-screen vertical title card
    PP_SLEEP_WALLPAPER_CYCLE = 6,      ///< /sdcard/wallpapers/ 多图轮播锁屏 / Rotating SD wallpapers folder
} pp_sleep_style_t;
#define PP_SLEEP_STYLE_COUNT 7

/// 休眠电源行为档位 / Sleep power behavior mode
typedef enum {
    PP_SLEEP_POWER_HYBRID = 0,         ///< 两级阶梯：30 分钟内瞬醒，超时自动转零功耗断电 / Hybrid light->deep
    PP_SLEEP_POWER_LIGHT  = 1,         ///< 快速睡眠：常驻浅睡，电源键毫秒级回到原页 / Fast light sleep
    PP_SLEEP_POWER_DEEP   = 2,         ///< 深度关机：锁屏即断电，长待机零耗电 / Immediate deep power-down
} pp_sleep_power_mode_t;
#define PP_SLEEP_POWER_MODE_COUNT 3

/// 书架多维排序模式 / Bookshelf sort order
typedef enum {
    PP_LIB_SORT_STATUS   = 0,          ///< 默认状态分组（文件夹/在读/未读/已读完/内置） / Status-grouped
    PP_LIB_SORT_RECENT   = 1,          ///< 最近阅读时间倒序 / Most recently read first
    PP_LIB_SORT_PROGRESS = 2,          ///< 阅读进度百分比倒序 / Reading progress descending
    PP_LIB_SORT_ADDED    = 3,          ///< 添加/修改时间倒序 / File modification time descending
    PP_LIB_SORT_TITLE    = 4,          ///< 书名升序 / Title ascending
} pp_lib_sort_mode_t;
#define PP_LIB_SORT_COUNT 5

/// 中文排版增强总档位（设置页第 3 项一键切换） / CJK enhancement level
typedef enum {
    PP_CJK_FULL_ENHANCE = 0,           ///< 禁则 + 标点挤压 + 盘古间距 + 断行重接（默认） / Full CLReq + unwrap
    PP_CJK_KINSOKU_ONLY = 1,           ///< 仅启用标点避头尾禁则 / Kinsoku line rules only
    PP_CJK_RAW_ORIGINAL = 2,           ///< 原样输出不处理 / Raw unmodified layout
} pp_cjk_mode_t;

/// 全局系统与阅读配置 / Global persistent configuration
typedef struct {
    bool              first_boot_done;
    epd_orientation_t orientation;
    bool              landscape_two_column;
    bool              ui_follow_reader_font;
    uint8_t           epub_image_mode;     ///< pp_epub_img_mode_t
    uint8_t           gc16_every_n_pages;  ///< 5 / 10 / 20 / 0(仅换章)
    uint8_t           sleep_timeout_min;   ///< 5 / 15 / 30 / 0(关闭)
    uint8_t           sleep_screen_style;  ///< pp_sleep_style_t
    uint8_t           sleep_power_mode;    ///< pp_sleep_power_mode_t
    bool              boot_anim_enabled;   ///< 开屏水墨短过渡动画开关 / Boot ink transition switch
    bool              dark_mode;           ///< 深色反色阅读模式 / Inverted dark display mode
    bool              gray8_fast_mode;     ///< 8 灰阶 30 相速刷波形 / Fast 8-gray 30-phase waveform
    bool              power_key_page_turn; ///< 阅读页短按右侧电源键翻下一页 / Power key turns page in reader
    bool              cbz_rtl_manga;       ///< CBZ 日漫左翻方向（左点下页、右点上页） / CBZ manga RTL paging
    bool              charge_led_enabled;  ///< CW32L010 充电指示灯开关（默认开启） / PMU charging LED switch
    bool              wifi_pin_required;   ///< 无线传书 6 位随机配对码保护（默认关闭） / Wi-Fi portal 6-digit PIN guard
    bool              auto_rotate;         ///< SC7A20H 自动横竖屏旋转（默认关闭零耗电） / Accelerometer auto-rotate
    int16_t           tz_offset_min;       ///< 本地时区偏移分钟数（默认 +480 东八区） / Local timezone offset in min
    uint8_t           lib_sort_mode;       ///< pp_lib_sort_mode_t
    uint16_t          wallpaper_index;     ///< /sdcard/wallpapers/ 轮播序号 / Wallpaper rotation index
    uint8_t           cjk_enhance_mode;    ///< pp_cjk_mode_t
    int8_t            active_preset;       ///< 0..2 或 -1(自定义微调)
    pp_reader_style_t style;
    pp_style_preset_t presets[PP_PRESET_COUNT];
} pp_config_t;

/// 8MB Octal PSRAM 静态大缓存池分区句柄 / 8MB PSRAM static arena slices
typedef struct {
    uint8_t *font_stream_pool;         ///< 2,048 KB 活动外置字体流与表常驻池 / Active TTF cache
    size_t   font_stream_cap;
    uint8_t *glyph_lru_pool;           ///< 2,048 KB 4bpp 字形位图 LRU 缓存池 / 4bpp glyph cache
    size_t   glyph_lru_cap;
    uint8_t *chapter_text_pool;        ///< 1,024 KB 当前章节文本与行布局池 / Chapter text & layout
    size_t   chapter_text_cap;
    uint8_t *epub_inflate_pool;        ///< 512 KB EPUB 单章流式解压工作池 / EPUB inflate workspace
    size_t   epub_inflate_cap;
    uint8_t *image_decode_pool;        ///< 512 KB 页面插图解码与 4bpp 双槽缓存池 / 4bpp image arena
    size_t   image_decode_cap;
} pp_psram_arenas_t;

/// 一次性静态划拨 PSRAM 核心缓存池。/ Initialize all static PSRAM arenas at boot.
bool pp_arenas_init(pp_psram_arenas_t *out);

/// 释放 PSRAM 核心缓存池（供宿主测试复位使用）。/ Release static PSRAM arenas (for host tests).
void pp_arenas_free(pp_psram_arenas_t *arenas);

/// 填充经过墨水屏实测调优的出厂默认配置。/ Populate factory default PicoPure configuration.
void pp_config_set_defaults(pp_config_t *cfg);

#ifdef __cplusplus
}
#endif
