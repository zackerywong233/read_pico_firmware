# 03. 系统软件架构、分区表与内存规划

为实现**高可靠性、极速迭代开发与超长待机续航**，本固件采用**自研 MIT 纯净板级抽象层 (`board_hal`)**，融合 `MindReset/read_pico_firmware` 的**模块化 ESP-IDF v6.1 板级驱动**与 `kiikoread` 的**单帧合并刷屏（Coalesced Paint）管线**。

---

## 1. 分层软件架构设计

整个代码库严格划分为 **硬件无关核心层 (`picopure_core`)** 与 **板级实现层 (`boards/*`)**。核心层不直接包含任何 `esp_*.h` 或 `driver/*.h` 头文件，从而使 90% 的中文排版（避头尾与标点挤压）、GBK 解码、EPUB 脚注解析、极简封面生成和 UI 状态机逻辑可以直接在 macOS / Linux 桌面上毫秒级编译预览。

```mermaid
flowchart TD
    subgraph APP["应用与状态机层 (picopure_app)"]
        SM["全局视图状态机 (Router & Event Loop)"]
        V1["书架视图 (view_library + 自动线装书封)"]
        V2["沉浸阅读视图 (view_reader + 页内脚注卡)"]
        V3["快捷浮层与字体专页 (view_overlay / font_panel / 一键摘录)"]
        V4["单页设置与定格休眠视图 (view_settings / sleep_retain)"]
    end

    subgraph CORE["纯 C/C++ 阅读核心层 (picopure_core - 双端共用)"]
        FB["4bpp 合并帧绘图器 (gfx_canvas_4bpp + Coalesced Dirty-Rect + qrcodegen)"]
        FONT["字体管理器 (UI 槽位隔离 + stb_truetype + 合成加粗 + PSRAM LRU)"]
        TYPESET["中文流式排版引擎 (避头尾 + 连续标点挤压 + 硬回车智能重接)"]
        TXT["TXT/EPUB 引擎 (UTF-8/GB18030 解码 + miniz 按章解压 + 页内脚注)"]
        DICT["本地离线词典引擎 (pdict / StarDict 二分正向最大匹配查词)"]
        STORE["本地持久化 (.pos 进度 + .cov 极简书封缓存 + 读书摘录.md 导出)"]
    end

    subgraph HAL["自研轻量硬件抽象层 (board_hal.h - MIT)"]
        IFACE["hal_display | hal_input | hal_fs | hal_pmu | hal_usb_msc | hal_wifi_portal"]
    end

    subgraph TARGET_ESP["真机后端: boards/read_pico (ESP-IDF v6.1)"]
        BSP["MindReset 官方 BSP (read_pico / 120MHz HPM)"]
        EPD["epdiy + e0470_epaper_waveform + SY7636A + FCA9555"]
        PMU["read_pico_pmu (CW32L010: VCOM / 电量 / RTC / 休眠)"]
        TP["cst836u (两点触控 + KEY1/KEY2/KEY3 电容键)"]
        SD["1-bit SDMMC + esp_tinyusb (U盘) + 按需启停 esp_http_server (无线传书)"]
    end

    subgraph TARGET_HOST["桌面模拟器后端: boards/host_sdl2 (macOS / Linux)"]
        SDL["SDL2 684×1216 16灰阶窗口 + 鼠标点击 + 键盘模拟 KEY1-3"]
        POSIX["本地文件夹映射模拟 /sdcard"]
    end

    APP --> CORE
    CORE --> HAL
    HAL --> TARGET_ESP
    HAL --> TARGET_HOST
```

---

## 2. 轻量板级抽象接口与帧合并契约 (`board_hal.h`)

自研纯净的 5 组 C 接口，内置 `Coalesced Paint` 脏矩形合并提交协议：

```c
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define EPD_PORTRAIT_WIDTH   684
#define EPD_PORTRAIT_HEIGHT  1216
#define EPD_LANDSCAPE_WIDTH  1216
#define EPD_LANDSCAPE_HEIGHT 684
#define EPD_FB_SIZE_BYTES    ((EPD_PORTRAIT_WIDTH * EPD_PORTRAIT_HEIGHT) / 2) // 4bpp = 415,872 B

typedef enum {
    EPD_ORIENT_0_PORTRAIT = 0,     // 0° 竖屏右手 (684×1216)
    EPD_ORIENT_90_LANDSCAPE_R,     // 90° 横屏右握柄 (1216×684 原生并口直推)
    EPD_ORIENT_180_PORTRAIT_L,     // 180° 竖屏左手倒握 (按键自动镜像)
    EPD_ORIENT_270_LANDSCAPE_L,    // 270° 横屏左握柄 (1216×684)
} epd_orientation_t;

typedef enum {
    EPD_REFRESH_FAST_DU = 0,   // ~180ms 无闪烁快速翻页
    EPD_REFRESH_FULL_GC16,     // ~620ms 16灰阶全刷清残影 / 含图页自动升级
    EPD_REFRESH_PARTIAL_GC16,  // 局部脏矩形灰阶刷新（菜单浮层/脚注/词典卡）
} epd_refresh_mode_t;

typedef enum {
    INPUT_EVT_NONE = 0,
    INPUT_EVT_KEY_SHORT,       // key_id: 1(KEY1), 2(KEY2), 3(KEY3), 4(POWER)
    INPUT_EVT_KEY_LONG,
    INPUT_EVT_TOUCH_TAP,       // x: 0..683, y: 0..1215
    INPUT_EVT_TOUCH_SWIPE_L,   // 向左滑 -> 下一页
    INPUT_EVT_TOUCH_SWIPE_R,   // 向右滑 -> 上一页
    INPUT_EVT_USB_PLUGGED,
    INPUT_EVT_USB_UNPLUGGED,
} input_event_type_t;

typedef struct {
    input_event_type_t type;
    uint8_t  key_id;
    uint16_t x;
    uint16_t y;
} hal_input_event_t;

typedef struct {
    uint8_t  battery_percent;  // 0..100 (来自 CW32L010，<=3% 触发双备份保护断电)
    bool     is_charging;
    int16_t  vcom_mv;          // 出厂校准 VCOM 毫伏值，如 -1620
    int8_t   ambient_temp_c;   // SY7636A 热敏电阻实时环境摄氏度 (传入波形 LUT 温补)
    uint16_t year;
    uint8_t  month, day, hour, minute;
} hal_pmu_status_t;

/* 1. 显示与单帧合并提交接口 (Coalesced Paint) */
bool hal_display_init(int16_t factory_vcom_mv);
void hal_display_set_orientation(epd_orientation_t orient);
uint8_t *hal_display_begin_frame(void);            // 开启帧事务并返回 PSRAM 4bpp 离屏缓冲
void hal_display_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h); // 累加脏矩形并集
void hal_display_commit_frame(epd_refresh_mode_t mode); // 单次激发波形并在完成后立即关闭 SY7636A 高压

/* 2. 输入事件队列（阻塞等待，支持空闲自动降频/Light Sleep） */
bool hal_input_wait_event(hal_input_event_t *out_evt, uint32_t timeout_ms);

/* 3. 存储、USB MSC 与按需启停手机无线文件管理台 */
bool hal_storage_mount(const char *mount_point);   // 默认 "/sdcard"
void hal_storage_unmount(void);
bool hal_usb_msc_start(void);                      // 卸载 VFS 并暴露 SDMMC 给电脑 U 盘
void hal_usb_msc_stop(void);                       // 停止 U 盘并重新挂载 "/sdcard"
bool hal_wifi_portal_start(char *out_ssid, char *out_url); // 按需初始化 Wi-Fi + HTTP 文件服务
void hal_wifi_portal_stop(void);                   // 立即 esp_wifi_stop() + deinit() 彻底断射频释放内存

/* 4. 电源管理与休眠 */
bool hal_pmu_get_status(hal_pmu_status_t *out_status);
void hal_pmu_enter_deep_sleep(void);               // 关闭 SY7636A/SDMMC，配置按键唤醒并深睡
void hal_pmu_power_off(void);                      // 通知 CW32L010 切断整机主电源轨
```

---

## 3. 16 MB Flash 分区表与 `LittleFS` 抗掉电存储规划 (`partitions.csv`)

固件总体积约 **1.3 MB ~ 1.6 MB**。内部 Flash 数据区采用 **`joltwallet/esp_littlefs` (`littlefs-project/littlefs`，BSD-3-Clause)** 替代传统易发生掉电索引损坏的 SPIFFS：
1. **双 OTA 槽位**：支持 `/sdcard/update.bin` 纯本地离线安全升级（失败自动回滚）。
2. **`assets` 只读系统资产区 (`LittleFS`)**：存放内置兜底字体子集 `builtin_subset.ttf`、`gbk_to_ucs2.bin` 编码表、`<12KB` `portal_ui.html.gz` 以及 **3 页交互式欢迎微书 `welcome_guide.epub`（《墨简·上手手札》，保证无 TF 卡开机也可完整体验阅读、脚注与查词）**。
3. **`lfs_state` 抗掉电运行态区 (`LittleFS` COW 写时复制)**：存放最近阅读会话双备份 `last_session.bin`、三组版式预设镜像与 Wi-Fi 站点凭证——即便阅读至电池 `0%` 突然断电，文件系统也 **100% 免受损（Power-loss Resilient）**。

> **工程实现注意**：ESP-IDF 分区表枚举无独立 `littlefs` 子类型，`SubType` 栏按官方规范填写 `spiffs`，挂载 `esp_vfs_littlefs_conf_t` 时**必须显式传入非空的 `.partition_label = "assets"` / `"lfs_state"`**。

```csv
# Name,      Type, SubType, Offset,   Size,     Flags
nvs,         data, nvs,     0x9000,   0x6000,
otadata,     data, ota,     0xf000,   0x2000,
phy_init,    data, phy,     0x11000,  0x1000,
ota_0,       app,  ota_0,   0x20000,  0x300000,
ota_1,       app,  ota_1,   0x320000, 0x300000,
assets,      data, spiffs,  0x620000, 0x200000,
lfs_state,   data, spiffs,  0x820000, 0x80000,
coredump,    data, coredump,0x8A0000, 0x10000,
# 剩余约 7.3 MB 预留供内置基础离线词包扩展
```

---

## 4. 8 MB Octal PSRAM 与片上 SRAM 内存预算

Read Pico 配备了高达 **8 MB (8,388,608 Bytes) 120MHz Octal PSRAM**，这是实现“零卡顿中文排版”的巨大硬件优势。我们对内部 SRAM 与外部 PSRAM 实行严格的职责分离：

### 4.1 片上内部 SRAM（约 512 KB）— 仅放实时与 DMA 关键数据
- **ESP32-S3 i80 LCD 16-bit 并口 DMA 行缓冲**：必须位于内部 DMA-capable SRAM（约 `32 KB`）。
- **FreeRTOS 任务栈**：主 UI 渲染与事件循环任务（`12 KB`）+ 后台章节索引扫描任务（`8 KB`）+ PMU/触控中断处理（`4 KB`）。
- **SDMMC 读写对齐缓冲**：`16 KB` 内部 RAM 缓冲，避免 PSRAM Cache Miss 拖慢扇区传输。
- **严格的射频内存门控（RF Memory Gating）**：蓝牙在编译期彻底禁用；Wi-Fi 与 LWIP 在开机、书架和阅读全流程**完全不调用 `init`**，因此平时内部 SRAM 空闲余量稳定保持在 **`> 300 KB`**；仅在用户主动进入「手机扫码传书」专页期间临时分配约 `95 KB` 网络缓冲，退出页面瞬间全额释放。

### 4.2 外部 8 MB Octal PSRAM — 视觉帧缓冲与大缓存池

| 内存区域 | 分配大小 | 用途与工程计算依据 |
| :--- | :---: | :--- |
| **1. 双 4bpp 全画幅帧缓冲 (`fb_front` + `fb_back`)** | `832 KB` | 单帧 `684 × 1216 ÷ 2 = 415,872 Bytes`（竖屏 `684×1216` 与横屏 `1216×684` 字节数完全相等，切换四向旋转零重新分配内存；且横屏恰为面板原生扫描方向，可跳过旋转直推 DMA！）。 |
| **2. `epdiy` 横屏转换与波形查找缓冲** | `850 KB` | 竖屏 `684×1216` 提交给 `1216×684` 原生并口扫描时的旋转与 LUT 运算缓冲。 |
| **3. 活动 TTF 字体流缓存 / 字体表常驻区** | `2,048 KB` | 缓存当前外置中文字体（如霞鹜文楷）的 `cmap`、`hmtx`、`loca` 索引表与高频块，避免每次查字形都读 TF 卡！ |
| **4. 4bpp 字形位图 LRU 缓存池 (`Glyph Cache`)** | `2,048 KB` | 按 `32×32 px` 4bpp 计算，单字仅占 `512 Bytes`；`2 MB` 可缓存 **~3,800 个不重复汉字位图**（覆盖 99.9% 日常现代汉语阅读，翻页几乎零光栅化开销！）。 |
| **5. 当前阅读章节文本与行布局池** | `1,024 KB` | 存放当前章与相邻前后章的解码后 Unicode 文本流及 `LayoutPage[]` 行坐标数组。 |
| **6. EPUB `miniz` 流式解压工作区** | `512 KB` | 解压单个 `.xhtml` 或流式提取内嵌插图压缩块时的临时 Arena 内存池。 |
| **7. 页面插图解码与 4bpp 双槽缓存池 (`Image Arena`)** | `512 KB` | 容纳全画幅 4bpp 抖动插图位图（`684×1120÷2 ≈ 383 KB`）及 `JPEGDEC/PNGdec` 扫描线抖动缓冲（`width×16 B`），支持后台预解码下页插图。 |
| **8. 安全机动余量 (Headroom)** | `~366 KB` | 应对超长目录树与大书库文件名排序。 |
| **总计** | **8,192 KB (8 MB)** | **零动态小块 `malloc` 碎片：全部大缓冲区在开机时一次性静态划拨**。 |

---

## 5. 多级低功耗与唤醒生命周期

墨水屏阅读器 99% 的阅读时间里屏幕是完全静止的（用户正在用眼睛看字，比如每页停留 15~40 秒）。如果这段时间让 ESP32-S3 双核满载空转，电池仅能撑十几个小时；通过三级电源调度，续航可提升 **8~15 倍**：

1. **翻页瞬态 (`Active Burst`，持续 `~200 ms`)**：
   - CPU 升频至 `240 MHz`，从 PSRAM 预渲染缓冲直接刷屏（或命中字形缓存排版），拉起 `SY7636A` 完成 `DU` 刷屏后**立即关闭 `SY7636A` 高压电**；随后后台预排版好下一页放入 `fb_back`。
2. **阅读静默态 (`Reading Idle / Light Sleep`，翻页后 `500 ms` ~ `15 min`)**：
   - 若后台预渲染已完成，`hal_input_wait_event()` 自动让系统进入 **ESP-IDF Auto Light Sleep**（保持 PSRAM 自刷新与上下文不丢失），配置 `CST836U` 触摸中断引脚（GPIO Wakeup）与机身右侧边框中部电源键唤醒。
   - 用户手指触碰屏幕或 `KEY3` 的瞬间，`< 3 ms` 唤醒 CPU，由于下一页早已在 `fb_back` 就绪，直接触发刷屏，**体感零延迟**！
3. **休眠锁屏态 (`Deep Sleep`，短按右侧边框中部电源键或闲置满 `15 min`)**：
   - 将当前精确字节偏移进度落盘至 `/sdcard/.picopure/progress/` 与 `LittleFS` 双备份，执行锁屏刷新，关闭 `SY7636A`，**将 `CST836U` 电容触控芯片置入 Hibernate 关闭触摸唤醒中断（彻底杜绝揣入口袋/背包挤压摩擦误唤醒耗电）**，卸载 `SDMMC`，仅保留**机身右侧边框中部实体电源键**作为唤醒源进入 **Deep Sleep**。
   - 短按右侧中部电源键唤醒后，检查 `esp_sleep_get_wakeup_cause()`，`< 800 ms` 恢复原阅读页。

---

## 6. 工业级边界防护：防死循环变砖、3% 低电安全关机与温度补偿

### 6.1 「坏书 / 坏字体」崩溃防死循环安全模式 (`Crash Guard`)
由于系统默认开机自动直达上次阅读书籍并挂载外置 TTF，一旦用户拷入损坏的畸形 EPUB 或残缺字体触发 CPU Panic 重启，极易陷入“开机 $\rightarrow$ 加载同一坏文件 $\rightarrow$ 再次崩溃”的无限重启假变砖（Bootloop）。本固件内置 `RTC_NOINIT_ATTR` 零开销自愈哨兵：

```c
RTC_NOINIT_ATTR uint32_t g_boot_guard_magic;
RTC_NOINIT_ATTR uint8_t  g_opening_in_progress; // 1: 正在挂载外置字库或打开上次书籍

void app_startup_dispatch(void) {
    esp_reset_reason_t reason = esp_reset_reason();
    bool crashed_while_opening = (g_boot_guard_magic == 0x5049434F) &&
                                 (g_opening_in_progress == 1) &&
                                 (reason == ESP_RST_PANIC || reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT);
    g_boot_guard_magic = 0x5049434F;

    if (crashed_while_opening) {
        g_opening_in_progress = 0;
        font_manager_reset_to_builtin(); // 强制回退 Flash 内置安全字体
        ui_enter_library_with_banner("⚠️ 上次打开的文件或字体异常已自动跳过，已恢复安全模式");
        return;
    }
    g_opening_in_progress = 1;
    // 正常直达上次阅读页；首屏稳定渲染满 2000ms 后由定时器清零 g_opening_in_progress = 0
}
```

### 6.2 两级低电量预警与 `3%` 临界落盘断电保护 (`Safe Low-Battery Cutoff`)
墨水屏无背光极易让人忘记充电；若电池电压跌破 `SY7636A` 升压门槛强行刷屏，会导致屏幕花屏卡死及最近进度丢失。通过 `CW32L010` PMU 实施两级守卫：
- **一级温和提醒（电量 `<= 10%`）**：绝不弹出打断阅读的烦人对话框，仅将阅读页底栏右侧电量文本切换为反色胶囊 `⚡8%`，温和提示寻找充电器。
- **二级临界安全关机（电量 `<= 3%` 或负载电压 `< 3.45V`）**：
  1. 立即阻塞输入，强制将当前阅读锚点同步写入 TF 卡 `.pos` 与内部 `LittleFS` `last_session.bin`；
  2. 趁剩余电量足以驱动最后一次高压，全屏 `GC16` 绘制干净的静态提示页：**`[ 🪫 电量已耗尽 · 阅读进度已安全保存 · 请连接 Type-C 充电 ]`**；
  3. 立即关闭 `SY7636A` 并调用 `hal_pmu_power_off()` 通知 `CW32L010` 切断主电源轨，保护锂电芯免受过放损伤。

### 6.3 环境温度自适应波形补偿 (`Ambient Thermal LUT`)
墨水屏电泳粒子黏度随温度显著变化（`< 10°C` 低温易发淡残缺，`> 35°C` 高温易发黑糊边）。每次激发 `epdiy` 刷屏前，驱动层读取 `SY7636A` 内置热敏通道实时摄氏度并传入官方 `e0470_epaper_waveform` 温度查找表（Thermal LUT），确保严冬户外与盛夏室内字迹黑度始终饱满一致。

---

> ◀ 上一篇：[02. 极简界面与操作逻辑规范](./02-ui-and-interaction-spec.md) ｜ 🏠 [总览](../README.md) ｜ 下一篇：[04. 本地文件系统与中文排版引擎 ▶](./04-local-files-and-cjk-engine.md)
