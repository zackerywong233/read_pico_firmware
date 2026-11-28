/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：墨简 (PicoPure) 轻量板级硬件抽象层与单帧合并刷屏（Coalesced Paint）契约。
 *
 * English: PicoPure lightweight board HAL and Coalesced Paint contract shared
 * identically by ESP32-S3 Read Pico hardware and macOS/Linux host simulators.
 *
 * 冻结：本头文件不得引入任何 esp_*.h 或平台专属头；VCOM 只读透传，刷屏结束必须断高压。
 * Frozen: Must not include esp_*.h or platform-private headers; VCOM is read-only
 * from PMU and high-voltage EPD rails must power down after each frame commit.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EPD_PORTRAIT_WIDTH   684
#define EPD_PORTRAIT_HEIGHT  1216
#define EPD_LANDSCAPE_WIDTH  1216
#define EPD_LANDSCAPE_HEIGHT 684
#define EPD_FB_SIZE_BYTES    ((EPD_PORTRAIT_WIDTH * EPD_PORTRAIT_HEIGHT) / 2)

/// 四向握持屏幕旋转方向 / Four-way ergonomic screen orientations
typedef enum {
    EPD_ORIENT_0_PORTRAIT = 0,     ///< 0° 竖屏右手 (684×1216) / 0° right-hand portrait
    EPD_ORIENT_90_LANDSCAPE_R,     ///< 90° 横屏右握柄 (1216×684) / 90° right-grip landscape
    EPD_ORIENT_180_PORTRAIT_L,     ///< 180° 竖屏左手倒握 (684×1216) / 180° left-hand inverted portrait
    EPD_ORIENT_270_LANDSCAPE_L,    ///< 270° 横屏左握柄 (1216×684) / 270° left-grip landscape
} epd_orientation_t;

/// 墨水屏合并刷新模式 / E-paper coalesced refresh modes
typedef enum {
    EPD_REFRESH_FAST_DU = 0,       ///< 快速二值无闪刷新 / Fast non-flashing binary DU update
    EPD_REFRESH_FULL_GC16,         ///< 整屏 16 灰阶清残影刷新 / Full-screen 16-gray GC16 update
    EPD_REFRESH_PARTIAL_GC16,      ///< 局部脏矩形 16 灰阶刷新 / Partial dirty-rect 16-gray update
} epd_refresh_mode_t;

/// 逻辑按键编号 / Logical hardware key identifiers
typedef enum {
    HAL_KEY_NONE  = 0,
    HAL_KEY_1     = 1,             ///< 下巴左电容键 / Left capacitive chin key
    HAL_KEY_2     = 2,             ///< 下巴中电容键 / Center capacitive chin key
    HAL_KEY_3     = 3,             ///< 下巴右电容键 / Right capacitive chin key
    HAL_KEY_POWER = 4,             ///< 右侧边框中部实体电源键 / Right-edge physical power key
} hal_key_id_t;

/// 统一输入事件类型 / Unified input event types
typedef enum {
    INPUT_EVT_NONE = 0,            ///< 超时无输入 / Idle timeout tick
    INPUT_EVT_KEY_SHORT,           ///< 按键短按（抬起触发） / Short key press on release
    INPUT_EVT_KEY_LONG,            ///< 按键长按（>=500ms） / Long key press (>=500ms)
    INPUT_EVT_TOUCH_TAP,           ///< 屏幕轻触点按 / Screen tap
    INPUT_EVT_TOUCH_LONG,          ///< 屏幕长按（>=420ms 查词） / Screen long-press (>=420ms dict)
    INPUT_EVT_TOUCH_SWIPE_L,       ///< 向左滑动翻页 / Leftward swipe
    INPUT_EVT_TOUCH_SWIPE_R,       ///< 向右滑动翻页 / Rightward swipe
    INPUT_EVT_USB_PLUGGED,         ///< USB 插入事件 / USB cable connected
    INPUT_EVT_USB_UNPLUGGED,       ///< USB 拔出事件 / USB cable disconnected
} input_event_type_t;

/// 输入事件载荷（x/y 已映射至当前旋转方向的逻辑画布坐标）
/// Input event payload (x/y already mapped to the active orientation's logical canvas)
typedef struct {
    input_event_type_t type;
    uint8_t  key_id;
    uint16_t x;
    uint16_t y;
} hal_input_event_t;

/// PMU 电池、VCOM、温度与硬件 RTC 快照 / PMU battery, VCOM, thermal, and hardware RTC snapshot
typedef struct {
    uint8_t  battery_percent;      ///< 电量百分比 0..100 / Battery SOC 0..100%
    uint16_t battery_mv;           ///< 电池端电压 mV / Battery voltage in mV
    bool     is_charging;          ///< 是否正在充电 / Charging state
    int16_t  vcom_mv;              ///< 出厂校准 VCOM 毫伏值（如 -1620） / Factory VCOM in mV
    int8_t   ambient_temp_c;       ///< SY7636A 实时环境摄氏度 / Ambient temperature in °C
    uint16_t year;                 ///< 硬件 RTC 年份 / RTC year
    uint8_t  month;                ///< 硬件 RTC 月份 / RTC month
    uint8_t  day;                  ///< 硬件 RTC 日期 / RTC day
    uint8_t  hour;                 ///< 硬件 RTC 小时 / RTC hour
    uint8_t  minute;               ///< 硬件 RTC 分钟 / RTC minute
} hal_pmu_status_t;

/* ---- 1. 显示与单帧脏矩形合并接口 / Display & Coalesced Paint ---- */

/// 使用 PMU 读出的出厂 VCOM 毫伏值初始化墨水屏显示子系统。
/// Initialize the e-paper display subsystem with the factory-calibrated VCOM.
bool hal_display_init(int16_t factory_vcom_mv);

/// 切换四向握持旋转方向（零内存重分配）。
/// Switch four-way screen orientation without reallocating framebuffers.
void hal_display_set_orientation(epd_orientation_t orient);

/// 获取当前屏幕旋转方向。
/// Query the active screen orientation.
epd_orientation_t hal_display_get_orientation(void);

/// 当前方向下的逻辑画布像素宽度（竖屏 684 / 横屏 1216）。
/// Logical canvas width in pixels for the active orientation (684 or 1216).
uint16_t hal_display_width(void);

/// 当前方向下的逻辑画布像素高度（竖屏 1216 / 横屏 684）。
/// Logical canvas height in pixels for the active orientation (1216 or 684).
uint16_t hal_display_height(void);

/// 开启单帧绘制事务并返回逻辑画布 4bpp 离屏帧缓冲（每字节两像素：高半字节左，低半字节右）。
/// Begin a coalesced frame transaction and return the logical 4bpp canvas buffer.
uint8_t *hal_display_begin_frame(void);

/// 累加本帧脏矩形区域并集。
/// Union a dirty rectangle into the current coalesced frame transaction.
void hal_display_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/// 单次提交脏矩形并激发墨水屏波形（含 SY7636A 温补），完成后立即关断高压电源轨。
/// Commit the coalesced dirty region in a single panel scan with thermal LUT and drop HV rails.
void hal_display_commit_frame(epd_refresh_mode_t mode);

/// 提交唤醒加载期单步轻量局部提示（走快速 DU 且不标记冷启清屏已完成，结束后立即断高压）。
/// Commit a single fast DU wake-in-progress hint without consuming the cold-boot clear baseline.
void hal_display_commit_wake_hint(void);

/* ---- 2. 内存与系统时钟接口 / PSRAM & Monotonic Clock ---- */

/// 在 8MB Octal PSRAM（或宿主堆）一次性分配清零大块缓冲区。
/// Allocate zero-initialized memory from 8MB Octal PSRAM (or host heap).
void *hal_psram_alloc(size_t bytes);

/// 释放由 hal_psram_alloc 分配的内存。
/// Free memory allocated by hal_psram_alloc.
void hal_psram_free(void *ptr);

/// 获取单调递增毫秒时间戳。
/// Monotonic uptime in milliseconds.
uint64_t hal_uptime_ms(void);

/// 设置或清除 RTC_NOINIT 崩溃守卫“正在打开外部文件/字体”标记。
/// Arm or clear the RTC_NOINIT Crash Guard opening-in-progress sentinel.
void hal_boot_set_opening_flag(bool opening);

/* ---- 3. 输入事件队列（空闲自动进入 Light Sleep） / Input Event Wait ---- */

/// 阻塞等待输入事件，最长等待 timeout_ms 毫秒；阅读静止期自动降频或进 Light Sleep。
/// Wait for the next input event up to timeout_ms, entering low-power idle when quiet.
bool hal_input_wait_event(hal_input_event_t *out_evt, uint32_t timeout_ms);

/* ---- 4. 文件系统、USB MSC、扫码传书与离线 OTA / Storage, Transfer & OTA ---- */

/// 只读内置 LittleFS 资产根目录（真机默认 "/assets"）。
/// Read-only built-in LittleFS assets root path (default "/assets").
const char *hal_assets_root(void);

/// 抗掉电 LittleFS 运行状态根目录（真机默认 "/lfs_state"）。
/// Power-loss resilient LittleFS state root path (default "/lfs_state").
const char *hal_state_root(void);

/// MicroSD 卡根目录（真机默认 "/sdcard"）。
/// MicroSD card mount root path (default "/sdcard").
const char *hal_sdcard_root(void);

/// 探测并挂载 MicroSD 卡（空 mount_point 时使用默认根路径）。
/// Probe and mount the MicroSD card.
bool hal_storage_mount(const char *mount_point);

/// 安全同步并卸载 MicroSD 卡。
/// Flush and unmount the MicroSD card.
void hal_storage_unmount(void);

/// 查询 MicroSD 卡当前是否已挂载就绪。
/// Return true if the MicroSD card is currently mounted and accessible.
bool hal_storage_is_mounted(void);

/// 查询 MicroSD 卡剩余可用空间（MB）。
/// Query free space on the MicroSD card in megabytes.
uint32_t hal_storage_free_mb(void);

/// 卸载本地 FATFS 并将 SDMMC 扇区通过 TinyUSB MSC 映射为电脑标准 U 盘。
/// Unmount VFS and expose the SD card to a host PC over TinyUSB MSC.
bool hal_usb_msc_start(void);

/// 停止 TinyUSB MSC 并重新挂载本地 "/sdcard"。
/// Tear down TinyUSB MSC and remount "/sdcard" locally.
void hal_usb_msc_stop(void);

/// 按需初始化 Wi-Fi（优先 3 秒重连已存家庭 STA，否则开本地热点）与 HTTP 文件管理服务。
/// Start on-demand Wi-Fi (3s STA reconnect or SoftAP fallback) and the HTTP file portal.
bool hal_wifi_portal_start(char *out_ssid, size_t ssid_cap,
                           char *out_pwd, size_t pwd_cap,
                           char *out_url, size_t url_cap,
                           bool *out_is_sta);

/// 轮询无线传书状态与 300 秒无操作倒计时剩余秒数；返回 false 表示已超时需立即关闭。
/// Poll active transfer status and remaining idle seconds; returns false on 300s idle timeout.
bool hal_wifi_portal_poll(uint32_t *out_idle_remain_sec,
                          char *out_status, size_t status_cap);

/// 立即停止 HTTP 服务并调用 esp_wifi_stop() + deinit() 物理切断射频、回收内存。
/// Stop HTTP server and completely power down and deinitialize Wi-Fi RF.
void hal_wifi_portal_stop(void);

/// 从本地文件（如 "/sdcard/update.bin"）执行双槽位安全离线 OTA 升级并重启。
/// Perform local offline OTA firmware update from bin_path with rollback protection.
bool hal_ota_apply_local_file(const char *bin_path, char *err_buf, size_t err_cap);

/* ---- 5. 电源管理、防误触深睡与临界断电 / PMU, Sleep & Safe Cutoff ---- */

/// 读取 CW32L010 电量、充电态、VCOM、SY7636A 温度与硬件 RTC。
/// Sample battery SOC, voltage, VCOM, SY7636A temperature, and RTC from CW32L010.
bool hal_pmu_get_status(hal_pmu_status_t *out_status);

/// 关闭 SY7636A、将 CST836U 置入休眠禁触控防口袋误触，仅保留右侧电源键唤醒进入深睡/软睡。
/// Shut down EPD rails, hibernate CST836U touch against pocket taps, and sleep until Power key.
void hal_pmu_enter_deep_sleep(void);

/// 通知 CW32L010 彻底切断整机主电源轨（3% 临界低电保护或长按关机）。
/// Request CW32L010 to cut main system power rails completely.
void hal_pmu_power_off(void);

/// 控制 CW32L010 板载白灯作为唤醒/加载期即时硬件指示（active=false 释放主机覆盖恢复充电指示）。
/// Drive CW32L010 onboard white LED for instant wake/load feedback (false clears host override).
void hal_pmu_set_wake_led(bool active);

#ifdef __cplusplus
}
#endif
