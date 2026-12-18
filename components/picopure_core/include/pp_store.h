/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：本地存储管理、双备份抗掉电阅读会话、config.json 持久化、确定性中式线装书封 (.cov)，
 *       以及遵循跨固件开放规范 ORD-1 (/sdcard/ReadingData/) 的阅读进度、阅读时长、
 *       26 周阅读热力图与结构化句子摘录引擎。
 *
 * English: Local directory bootstrap, dual-backup power-loss-resilient session
 * store (.pos + LittleFS last_session.bin), config.json persistence, deterministic
 * Chinese thread-bound cover generator (.cov), and OpenInk Reading Data v1.0 (ORD-1)
 * reading progress, duration analytics, 26-week heatmap, and sentence excerpts.
 *
 * 冻结：阅读进度与摘录同步遵循 ORD-1 纯文本跨固件规范落盘至 TF 卡 /ReadingData/，
 *       并保持 LittleFS 双备份防止 0% 掉电损坏。
 * Frozen: Persist reading records and excerpts to /ReadingData/ following the
 * cross-firmware ORD-1 spec while mirroring active state into LittleFS.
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

#define PP_COVER_THUMB_W       96
#define PP_COVER_THUMB_H       132
#define PP_COVER_THUMB_BYTES   (((PP_COVER_THUMB_W + 1) / 2) * PP_COVER_THUMB_H) // 6,336 B

#define PP_HEATMAP_WEEKS       26
#define PP_HEATMAP_DAYS        (PP_HEATMAP_WEEKS * 7) // 182 days
#define PP_MAX_BOOK_RECORDS    128
#define PP_MAX_PAGE_EXCERPTS   32

/// 阅读锚点双备份快照（同时适用于流式字节偏移与结构化章节块偏移） / Dual-backup session anchor
typedef struct {
    uint32_t magic;                    ///< 0x50505331 ("PPS1")
    uint32_t book_crc32;               ///< ORD-1 书籍大小+首尾块内容指纹 / Content fingerprint
    uint32_t file_size;                ///< 文件精确字节数 / Exact file size in bytes
    char     format[12];               ///< 大写格式标识（TXT/EPUB/MD/MOBI/FB2/CBZ/HTML/RTF）
    char     book_path[PP_MAX_PATH];   ///< 最近一次打开时的完整路径 / Full file path
    char     book_title[PP_MAX_NAME];  ///< 展示书名 / Display title
    char     chapter_name[PP_MAX_NAME];///< 当前章节标题 / Current chapter title
    uint32_t spine_index;              ///< 章节或 Spine 编号 / Spine or chapter index
    uint32_t byte_offset;              ///< 流式精确字节偏移或块内码点偏移 / Byte or cp offset
    uint16_t block_index;              ///< 结构化文档块号 / Block index
    uint8_t  progress_pct;             ///< 全书百分比 0..100 / Progress 0..100%
    uint32_t total_read_sec;           ///< 该书累计有效阅读秒数 / Cumulative reading seconds
    uint32_t read_sessions;            ///< 打开会话次数 / Reading session count
} pp_reading_anchor_t;

/// ORD-1 单条结构化句子摘录记录（对应 /ReadingData/excerpts.jsonl） / Structured sentence excerpt
typedef struct {
    char     id[12];                   ///< 8 位十六进制去重 ID / 8-hex unique ID
    uint32_t book_crc32;               ///< 关联书籍内容指纹 / Book CRC32 ID
    char     title[PP_MAX_NAME];       ///< 书名 / Book title
    char     chapter[PP_MAX_NAME];     ///< 章节名 / Chapter name
    uint8_t  progress_pct;             ///< 摘录处百分比 / Progress %
    uint32_t spine_index;              ///< 原文 Spine/章节索引 / Spine index
    uint16_t block_index;              ///< 原文块号 / Block index
    uint32_t offset;                   ///< 块内起始码点或文件字节偏移 / Start offset
    uint16_t char_len;                 ///< 摘录码点长度（用于正文下划线回显） / Character length
    char     created_at[20];           ///< YYYY-MM-DDTHH:MM
    char     text[512];                ///< 摘录正文 UTF-8 / Excerpt body UTF-8
    char     note[128];                ///< 可选批注或词典释义 / Optional note
} pp_excerpt_t;

/// ORD-1 书籍阅读记录摘要条目（用于阅读记录面板展示） / Per-book reading record summary
typedef struct {
    uint32_t book_crc32;
    char     title[PP_MAX_NAME];
    char     rel_path[PP_MAX_PATH];
    char     format[12];
    uint8_t  progress_pct;
    uint32_t total_read_sec;
    uint32_t read_sessions;
    char     updated_at[20];
} pp_book_record_t;

/// ORD-1 全量阅读统计与 26 周热力图聚合快照 / Aggregated reading analytics & 26-week heatmap
typedef struct {
    uint32_t         today_read_sec;               ///< 今日阅读秒数 / Today's reading seconds
    uint32_t         today_pages;                  ///< 今日翻页数 / Today's turned pages
    uint32_t         total_read_sec;               ///< 历史累计阅读总秒数 / Lifetime reading seconds
    uint32_t         total_pages;                  ///< 历史累计翻页数 / Lifetime turned pages
    uint16_t         active_days;                  ///< 有阅读记录的总天数 / Total active days
    uint16_t         current_streak;               ///< 当前连续阅读天数 / Current daily streak
    uint16_t         longest_streak;               ///< 历史最长连续天数 / Longest daily streak
    uint16_t         books_reading;                ///< 在读书籍数 (1..99%) / Books in progress
    uint16_t         books_finished;               ///< 已读完书籍数 (100%) / Finished books
    uint16_t         total_excerpts;               ///< 累计摘录条数 / Total saved excerpts
    uint8_t          heatmap[PP_HEATMAP_DAYS];     ///< 近 182 天 0..4 阶热力等级（[181]=今日）
    uint8_t          recent_book_count;
    pp_book_record_t recent_books[6];              ///< 最近阅读书籍与时长排行
} pp_stats_overview_t;

/// 确保空 TF 卡自动建立 /Books, /Fonts, /Dicts, /Lockscreen, /ReadingData 与 /.picopure 目录树。
/// Auto-create standard PicoPure and ORD-1 (/ReadingData) directories on a mounted MicroSD card.
void pp_store_ensure_sd_dirs(void);

/// 计算 ORD-1 跨固件书籍指纹 CRC32（文件字节长 + 头 2KB + 尾 2KB，移动目录保持不变）。
/// Compute deterministic ORD-1 content fingerprint CRC32 from file size + head/tail 2KB blocks.
uint32_t pp_store_book_crc32(const char *book_path);

/// 加载全局配置（优先 /sdcard/.picopure/config.json，回退 /lfs_state/config.json，再回退默认）。
/// Load global config from SD card or LittleFS mirror, falling back to factory defaults.
void pp_store_load_config(pp_config_t *out_cfg);

/// 保存全局配置至 SD 卡与内部抗掉电 LittleFS 双端。
/// Persist global config to both SD card and power-loss resilient LittleFS.
bool pp_store_save_config(const pp_config_t *cfg);

/// 保存单书阅读进度（同步写入 ORD-1 /ReadingData/progress.tsv、.pos 与 LittleFS last_session.bin）。
/// Save per-book progress to ORD-1 progress.tsv, .pos sidecar, and LittleFS last_session.bin.
bool pp_store_save_progress(const pp_reading_anchor_t *anchor);

/// 合并单次落盘阅读进度与活跃时长/翻页统计，避免每次翻页重复读写 progress.tsv。
/// Coalesce progress persistence and reading activity into a single progress.tsv update per turn.
bool pp_store_save_progress_and_activity(const pp_reading_anchor_t *anchor,
                                         uint32_t add_read_sec, uint32_t add_pages,
                                         bool new_session,
                                         const hal_pmu_status_t *pmu_opt);

/// 按书籍 CRC32（兼容读取外部固件写入的 ORD-1 progress.tsv）查询已保存的阅读进度与累计时长。
/// Load saved reading progress & cumulative duration by CRC32 (interoperable with ORD-1 progress.tsv).
bool pp_store_load_progress(uint32_t book_crc32, pp_reading_anchor_t *out_anchor);

/// 按相对路径与文件大小回退查询 ORD-1 进度（供跨固件首次路径匹配）。
/// Fallback ORD-1 lookup by relative path when another firmware used path-based matching.
bool pp_store_load_progress_by_path(const char *full_path, uint32_t book_crc32,
                                    pp_reading_anchor_t *out_anchor);

/// 一次性读取 ORD-1 progress.tsv 全部书籍进度摘要（供书架目录扫描 O(1) 匹配，避免启动期逐书重读 I/O）。
/// Load all ORD-1 progress.tsv book summaries in a single pass for fast bookshelf directory scanning.
int pp_store_load_progress_summaries(pp_book_record_t *out_list, int max_count);

/// 读取最近一次在读书籍会话（优先最新 ORD-1 记录或 LittleFS 会话）。
/// Load the most recent reading session for instant cold-boot resume and bookshelf Resume card.
bool pp_store_load_last_session(pp_reading_anchor_t *out_anchor);

/// 累加活跃阅读时长、翻页数与会话计数，落盘至 ORD-1 daily_stats.tsv 与 progress.tsv。
/// Accumulate active reading seconds & turned pages into ORD-1 daily_stats.tsv and progress.tsv.
bool pp_store_record_reading_activity(const pp_reading_anchor_t *anchor_opt,
                                      uint32_t add_read_sec, uint32_t add_pages,
                                      bool new_session,
                                      const hal_pmu_status_t *pmu_opt);

/// 读取并聚合 ORD-1 阅读统计总览与近 26 周（182 天）5 阶热力图数据。
/// Load and compute ORD-1 reading duration metrics, streaks, and 26-week heatmap levels.
bool pp_store_load_stats_overview(const hal_pmu_status_t *pmu_opt, pp_stats_overview_t *out_stats);

/// 保存一条结构化句子摘录（同步写入 ORD-1 /ReadingData/excerpts.jsonl 与 /读书摘录.md）。
/// Save a structured sentence excerpt to ORD-1 excerpts.jsonl and human-readable 读书摘录.md.
bool pp_store_save_excerpt(const pp_excerpt_t *excerpt, const hal_pmu_status_t *pmu_opt);

/// 查询摘录列表（filter_book_crc32 == 0 返回全书库最新摘录，非 0 仅返回指定书籍摘录），返回条数。
/// Load saved excerpts newest-first (optionally filtered by book_crc32); returns count loaded.
int pp_store_load_excerpts(uint32_t filter_book_crc32, pp_excerpt_t *out_list, int max_count);

/// 按 8 位 ID 删除指定摘录记录。
/// Delete a saved excerpt by its 8-hex ID from ORD-1 excerpts.jsonl.
bool pp_store_delete_excerpt(const char *excerpt_id);

/// 兼容快捷文本/生词摘录追加接口（内部自动走 ORD-1 excerpts.jsonl + 读书摘录.md 双写）。
/// Convenience wrapper appending both an ORD-1 excerpt entry and a 读书摘录.md Markdown quote.
bool pp_store_append_clipping(const char *book_title, const char *chapter_name,
                              uint8_t progress_pct, const char *body_utf8,
                              const hal_pmu_status_t *pmu_opt);

/// 生成或读取 96×132 极简中式线装微缩书封 (.cov)。
/// Load cached 96x132 4bpp minimalist Chinese thread-bound cover or synthesize & cache it.
bool pp_store_get_or_build_mini_cover(uint32_t book_crc32, const char *clean_title,
                                      const char *format_tag, uint8_t out_4bpp[PP_COVER_THUMB_BYTES]);

/// 在全屏画布上直接绘制高清大尺寸中式线装书封锁屏页。
/// Render a full-screen minimalist Chinese thread-bound book cover onto the lockscreen canvas.
void pp_store_draw_fullscreen_cover(pp_canvas_t *c, uint32_t book_crc32,
                                    const char *clean_title, const char *badge_str,
                                    uint8_t progress_pct);

/// 在指定矩形内绘制 26 周（182 天）5 阶灰阶墨水屏阅读热力图组件。
/// Draw the 26-week (182-day) 5-level grayscale reading heatmap inside (x, y, w, h).
void pp_store_draw_heatmap_box(pp_canvas_t *c, int x, int y, int w, int h,
                               const pp_stats_overview_t *stats);

/// 绘制全屏「阅读记录与 26 周热力图」休眠锁屏画面。
/// Render a full-screen 26-week reading heatmap & streak card for zero-power lockscreen sleep.
void pp_store_draw_fullscreen_heatmap(pp_canvas_t *c, const pp_stats_overview_t *stats,
                                      const char *active_book_title);

/* ---- 4bpp 预渲染锁屏缓存与书籍收藏持久化 / 4bpp Lockscreen Cache & Favorites Store ---- */

/// 尝试从 TF 卡预渲染缓存读取匹配的 4bpp 整屏锁屏帧缓冲（零解码瞬间锁屏）。
/// Load a matching pre-rendered 4bpp lockscreen framebuffer from SD cache if valid.
bool pp_store_lock_cache_load(uint8_t *dst_fb, uint16_t width, uint16_t height,
                              uint8_t style, uint32_t key_hash);

/// 将渲染好的 4bpp 锁屏帧缓冲原子写入 TF 卡缓存（供下次秒级锁屏复用）。
/// Atomically cache a rendered 4bpp lockscreen framebuffer to SD for instant reuse.
bool pp_store_lock_cache_save(const uint8_t *src_fb, uint16_t width, uint16_t height,
                              uint8_t style, uint32_t key_hash);

/// 清理 TF 卡锁屏与微缩封面缓存，返回删除文件数。
/// Purge cached lockscreen raw frames and mini cover files; returns number removed.
int pp_store_clear_visual_caches(void);

/// 一次性读取全部收藏书籍 CRC32 指纹（双备份于 /ReadingData/favorites.txt 与 /lfs_state/favorites.txt）。
/// Load all favorited book CRC32 IDs from SD/LittleFS dual-backup favorites list.
int pp_store_load_favorites(uint32_t *out_crcs, int max_count);

/// 查询指定书籍 CRC32 是否已收藏。
/// Check whether a book CRC32 is currently marked as favorite.
bool pp_store_is_favorite(uint32_t book_crc32);

/// 切换指定书籍的收藏状态并双备份落盘，返回切换后的收藏状态。
/// Toggle a book's favorite status and persist to dual-backup storage; returns new state.
bool pp_store_toggle_favorite(uint32_t book_crc32);

#ifdef __cplusplus
}
#endif
