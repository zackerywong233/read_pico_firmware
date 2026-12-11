/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：字体管理与光栅化子系统：支持 .ttf/.otf/.ttc 中文家族名解析、UI 槽位硬隔离、
 *       三级缺字无缝回退、4 档不改步进宽度的笔画合成加粗、4 档 Gamma/二值黑度与 2MB LRU 缓存。
 *
 * English: Font management and rasterization subsystem supporting .ttf/.otf/.ttc
 * Chinese family name extraction, hard UI slot isolation, 3-tier fallback chain,
 * 4-level advance-preserving synthetic bold, 4-level Gamma/binary contrast, and
 * a 2MB 4bpp glyph bitmap LRU cache.
 *
 * 冻结：合成加粗与对比度变更不得改动逻辑 advance_x（免重排秒切）；UI 槽位默认绑定内置安全字体。
 * Frozen: Synthetic bold and contrast modes must never alter logical advance_x;
 * UI slots default to the built-in font for overflow-free layout stability.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pp_canvas.h"
#include "pp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PP_MAX_FONT_FACES 24

/// 逻辑字体角色 / Logical font role
typedef enum {
    PP_FONT_ROLE_UI_FIXED = 0,     ///< 状态栏/页脚/书架固定槽位字体 / Isolated UI slot font
    PP_FONT_ROLE_BODY     = 1,     ///< 阅读器正文字体（三级回退链） / Reader body font chain
    PP_FONT_ROLE_HEADING  = 2,     ///< 章节标题粗体（优先同族 Bold，否则合成加粗） / Heading bold
} pp_font_role_t;

/// 扫描得到的本地字库条目 / Scanned font face descriptor
typedef struct {
    char    file_name[PP_MAX_NAME];    ///< 文件名（空串代表内置圆体） / Filename ("" = builtin)
    char    display_name[PP_MAX_NAME]; ///< 提取出的中文家族名 + 子族名 / Chinese display name
    uint8_t face_index;                ///< TTC 合集内 face 索引 / TTC face index
    bool    is_bold_subfamily;         ///< 子族名是否含 Bold/Semibold / True if bold face
    bool    is_builtin;                ///< 是否为 Flash 内置字体 / True if built-in font
} pp_font_entry_t;

/// 4bpp 缓存字形描述符 / Cached 4bpp glyph bitmap descriptor
typedef struct {
    int8_t        x_off;               ///< 相对基线 X 像素偏移 / X bearing offset from cursor
    int8_t        y_off;               ///< 相对基线 Y 像素偏移 / Y offset from baseline
    uint8_t       width;               ///< 位图像素宽 / Bitmap width
    uint8_t       height;              ///< 位图像素高 / Bitmap height
    uint8_t       advance_x;           ///< 逻辑水平步进宽度（不受加粗影响） / Logical X advance
    const uint8_t *bitmap_4bpp;        ///< 紧凑 4bpp 灰阶位图（0x0=黑, 0xF=白） / 4bpp glyph pixels
} pp_glyph_t;

/// 初始化字体管理器，加载内置兜底字体并绑定 2MB 表缓冲与 2MB LRU 字形池。
/// Initialize the font subsystem, load built-in font, and bind PSRAM caches.
bool pp_font_init(pp_psram_arenas_t *arenas);

/// 释放字体文件句柄与内部缓冲。/ Close open font file handles and release internal state.
void pp_font_shutdown(void);

/// 强制回退至内置安全字体（供拔卡防护或 Crash Guard 安全模式调用）。
/// Force fallback to the built-in flash font (used on SD removal or Crash Guard recovery).
void pp_font_reset_to_builtin(void);

/// 浅睡/卸载 SD 卡前安全关闭外置流式字体文件句柄（保留常驻表与字形缓存，免重建）。
/// Close streamed external font FILE handles before SD unmount/sleep while keeping resident tables & glyph cache.
void pp_font_suspend_files(void);

/// 浅睡唤醒/重新挂载 SD 卡后恢复外置流式字体文件句柄。
/// Reopen suspended streamed external font FILE handles after SD remount/wake.
void pp_font_resume_files(void);

/// 无线传书或 USB U 盘期间硬锁外置字体磁盘 I/O（立即关闭句柄并阻止后台惰性重开，回退内置常驻字库）。
/// Hard-lock external font SD I/O during Wi-Fi transfer or USB MSC (closes handles and blocks lazy reopen).
void pp_font_set_external_io_locked(bool locked);

/// 扫描 /sdcard/Fonts 目录提取 .ttf/.otf/.ttc 中文名并更新可用字体列表。
/// Scan /sdcard/Fonts, extract Chinese family names via fseek, and populate the face list.
int pp_font_scan_directory(const char *fonts_dir);

/// 获取已扫描的可用字体总数（含第 0 项内置圆体）。/ Return total available font entries.
int pp_font_count(void);

/// 按索引读取字体条目信息。/ Get font entry metadata at index.
const pp_font_entry_t *pp_font_get_entry(int index);

/// 选择当前阅读器正文字体（file_name 为空表示内置圆体）；同时自动探测 fallback.ttf 与同族 Bold。
/// Activate the reader body font ("" = builtin) and auto-bind fallback.ttf & family Bold.
bool pp_font_select_body(const char *fonts_dir, const char *file_name, uint8_t face_index);

/// 设置是否允许界面字体跟随正文字体（默认 false 硬隔离保护页脚与菜单）。
/// Configure whether UI slots follow the reader body font (false = isolated built-in UI font).
void pp_font_set_ui_follow(bool follow);

/// 清空 2MB 4bpp 字形位图 LRU 缓存（切换加粗/黑度时调用，无需重新分页！）。
/// Flush the 2MB 4bpp glyph bitmap cache without repaginating chapters.
void pp_font_clear_glyph_cache(void);

/// 查询单个 Unicode 码点的逻辑水平步进宽度（常驻 hmtx/cmap，零光栅化开销）。
/// Measure logical horizontal advance in pixels without rasterizing outlines.
int pp_font_measure_advance(pp_font_role_t role, uint8_t font_size_px, uint32_t codepoint);

/// 获取指定字号下的标准上行高度（ascent，正值像素）。
/// Return positive ascent above baseline in pixels for font_size_px.
int pp_font_get_ascent(pp_font_role_t role, uint8_t font_size_px);

/// 获取（优先命中 2MB LRU 缓存，未命中则光栅化并做合成加粗与 Gamma 映射）单个字形位图。
/// Fetch or rasterize a 4bpp glyph with synthetic bold and Gamma/binary contrast applied.
bool pp_font_get_glyph(pp_font_role_t role, uint8_t font_size_px,
                       uint8_t weight_level, uint8_t contrast_mode,
                       uint32_t codepoint, pp_glyph_t *out_glyph);

/// 在画布 (x, y_top) 绘制单行 UTF-8 文本，超过 max_width_px 时自动省略截断 `…`，返回绘制像素宽。
/// Draw a single-line UTF-8 string clipped with ellipsis to max_width_px; returns width drawn.
int pp_font_draw_utf8(pp_canvas_t *c, pp_font_role_t role, uint8_t font_size_px,
                      uint8_t weight_level, uint8_t contrast_mode, uint8_t fg_gray4,
                      int x, int y_top, int max_width_px, const char *utf8);

/// 测量单行 UTF-8 文本像素总宽度。/ Measure pixel width of a UTF-8 string.
int pp_font_measure_utf8(pp_font_role_t role, uint8_t font_size_px, const char *utf8);

/// 解码 UTF-8 字符串的下一个 Unicode 码点并推进指针。/ Decode next UTF-8 codepoint.
uint32_t pp_utf8_next(const char **p);

#ifdef __cplusplus
}
#endif
