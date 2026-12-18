/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：墨简 (PicoPure) 全局四视图状态机与交互控制器（桌面模拟器与 ESP32-S3 真机 100% 共用）。
 *
 * English: PicoPure global four-view state machine and interaction controller
 * shared 100% identically between desktop simulators and ESP32-S3 Read Pico hardware.
 *
 * 冻结：全系统严禁引入超过四主视图的多级嵌套滚动菜单；任意界面长按 KEY2 必须一键回书架。
 * Frozen: Strictly maintain four primary views without nested scrolling menus;
 * holding KEY2 on any active screen must return to the Bookshelf.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "board_hal.h"
#include "pp_book.h"
#include "pp_dict.h"
#include "pp_store.h"
#include "pp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 全局视图枚举 / Global UI state machine views
typedef enum {
    PP_VIEW_LIBRARY = 0,               ///< 视图一：本地书架与文件夹分页浏览 / Bookshelf & folder browser
    PP_VIEW_READER,                    ///< 视图二：96% 屏占比沉浸阅读页 / Immersive reader
    PP_VIEW_READER_MENU,               ///< 视图三：阅读底部半屏快捷控制浮层 / Reader quick-control sheet
    PP_VIEW_FONT_SETTINGS,             ///< 子专页：上预览下双签无滚动字体精调面板 / Live-preview font panel
    PP_VIEW_FOOTNOTE_POPOVER,          ///< 半屏卡：EPUB 页内免跳转注释预览 / Inline footnote popover
    PP_VIEW_DICT_POPOVER,              ///< 半屏卡：离线词典释义与缩扩词卡片 / Offline dictionary popover
    PP_VIEW_EXCERPT_POPOVER,           ///< 半屏卡：智能选句/前后扩句摘录浮层 / Smart sentence excerpt popover
    PP_VIEW_BOOK_FINISHED_POPOVER,     ///< 半屏卡：全文已读完收官与返回书架入口 / End-of-book return-to-library sheet
    PP_VIEW_READING_STATS,             ///< 双签专页：阅读记录、26周热力图与金句摘录簿 / Reading stats & heatmap
    PP_VIEW_IMAGE_LIGHTBOX,            ///< 灯箱态：1216×684 横向全屏高清看图 (1x/2x) / Landscape image lightbox
    PP_VIEW_TOC,                       ///< 目录态：整页翻页章节目录 / Paginated chapter TOC
    PP_VIEW_CHAPTER_SEARCH,            ///< 检索态：本章关键词搜索与一键直跳浮层 / Chapter keyword search view
    PP_VIEW_SETTINGS,                  ///< 视图四：单页 6 项极简设置 / Single-page 6-item settings
    PP_VIEW_WIFI_TRANSFER,             ///< 协同态：按需双二维码扫码无线传书（5分自关） / On-demand QR portal
    PP_VIEW_USB_MSC,                   ///< 协同态：电脑 USB-C 免拔卡 U 盘模式 / Driverless USB MSC
    PP_VIEW_SLEEP,                     ///< 休眠态：定格当前页或线装书封深睡锁屏 / Zero-power sleep screen
    PP_VIEW_LOW_BATTERY_CUTOFF,        ///< 保护态：3% 临界低电双备份落盘断电页 / 3% safe low-battery cutoff
} pp_view_t;

/// 启动选项（接收来自 main/app_main.c 的 RTC_NOINIT 安全模式恢复标志）
/// Startup options passed from hardware boot entry
typedef struct {
    bool    safe_mode_recovery;        ///< 上次打开文件/字体崩溃触发了 Crash Guard / Crash Guard triggered
    int16_t factory_vcom_mv;           ///< 出厂校准 VCOM 毫伏值（设置页只读展示） / Read-only VCOM in mV
} pp_startup_opts_t;

/// 初始化核心引擎、8MB PSRAM 池、字库、词典并渲染首帧画面（有在读书籍 <800ms 直达阅读页）。
/// Initialize PicoPure subsystems, static PSRAM arenas, and render the initial view.
bool pp_app_init(const pp_startup_opts_t *opts);

/// 单步处理一个输入或空闲超时事件（供宿主自动化测试逐步驱动，亦由主循环调用）。
/// Dispatch a single input or timeout event through the PicoPure state machine.
void pp_app_step_event(const hal_input_event_t *evt);

/// 运行阻塞式低功耗主事件循环（真机入口直接调用）。
/// Run the main blocking event loop with automatic idle sleep and watchdog checks.
void pp_app_run_loop(void);

/// 查询当前所处视图状态（供宿主回归测试断言）。
/// Query the active UI view state (used by host regression tests).
pp_view_t pp_app_current_view(void);

/// 获取当前全局配置指针（供宿主测试检查）。
/// Access the active PicoPure configuration (for host inspection).
const pp_config_t *pp_app_config(void);

/// 释放全部应用与引擎资源（供宿主测试干净退出）。
/// Tear down application state and static arenas cleanly.
void pp_app_shutdown(void);

#ifdef __cplusplus
}
#endif
