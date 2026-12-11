# AGENTS.md

面向 AI agent 的仓库入口。人类也可读。产品概述、硬件表、引脚、编译命令见 [README.md](README.md)。

Agent entry for this tree. Humans can read it too. Product overview, hardware, pinout and flash commands live in [README.md](README.md).

新人（人或 agent）上手看 [docs/ONBOARDING.md](docs/ONBOARDING.md)；接手进行中的任务先看 [docs/HANDOFF.md](docs/HANDOFF.md)；完整产品与工程规范见 `docs/01..05-*.md` 与 `docs/interactive-spec.html`。

Newcomers (human or agent): read [docs/ONBOARDING.md](docs/ONBOARDING.md). Taking over an in-flight task: read [docs/HANDOFF.md](docs/HANDOFF.md) first. Full engineering specifications live in `docs/01..05-*.md` and `docs/interactive-spec.html`.

## 构建与验证 / Build & Verification

真机固件需要 ESP-IDF v6.1。`components/read_pico/read_pico_flash_hpm.c` 依赖 v6 才有的 `esp_flash_chips/spi_flash_override.h`。

Hardware builds require ESP-IDF v6.1. `components/read_pico/read_pico_flash_hpm.c` needs `esp_flash_chips/spi_flash_override.h` (v6 only).

```bash
# ESP32-S3 真机固件编译 / ESP32-S3 firmware build
idf.py set-target esp32s3
idf.py build

# 本机零依赖宿主机回归测试与模拟器冒烟 / Local host regression suite & simulator smoke test
bash tools/run_picopure_host_tests.sh
```

- `sdkconfig.defaults`：真机 120 MHz flash / PSRAM 时序（关闭蓝牙，Wi-Fi 仅按需启动，开启 Tickless Idle 与 TinyUSB MSC），依赖板上 Zbit 型号。/ Product board timing for 120 MHz flash / Octal PSRAM (BT disabled, Wi-Fi strictly on-demand, Tickless Idle & TinyUSB MSC enabled); depends on the Zbit part.
- `sdkconfig.ci`：默认 80 MHz 时序，仅验证能否编过。/ Default 80 MHz timing; compile-only CI check.
- **开发环境约定**：当前开发机未安装本地 ESP-IDF，不要在本机搜索或运行 `idf.py`；本地先跑 `bash tools/run_picopure_host_tests.sh` 验证全栈回归测试与 `host_sim`，固件完整编译通过推送到 GitHub Actions 构建验证。/ **Dev machine note**: ESP-IDF is not installed locally; do not probe or run `idf.py` locally. Run `bash tools/run_picopure_host_tests.sh` locally and push to GitHub Actions for full firmware builds.

不要在没有对应 flash 的机器上把 CI 配置当产品默认。/ Do not ship the CI timing as the product default.

## 目录职责 / Layout

本仓库运行 **墨简 (PicoPure)** —— 面向小纸 Pico 的纯粹本地优先中文电子书阅读器固件，采用「硬件无关核心层 + 双端 `board_hal`」架构，使 ESP32-S3 真机与 macOS/Linux 宿主机模拟器 100% 共享核心排版、解析与四视图状态机源码。

This repository implements **PicoPure (墨简)** — a pure local-first Chinese e-book reader firmware built around a hardware-agnostic `picopure_core` + `board_hal` split shared 100% between ESP32-S3 hardware and macOS/Linux desktop simulators.

| 路径 / Path | 职责 / Role |
| --- | --- |
| `main/app_main.c` | ESP32-S3 启动入口：`RTC_NOINIT` Crash Guard 检测、官方 BSP 初始化（0mA 射频静默）、CW32L010 出厂 VCOM 读取、OTA 回滚校验，随后移交 `pp_app_run_loop()`。/ Boot entry: Crash Guard, BSP init (0mA RF off), PMU VCOM load, OTA rollback check, and handoff to `pp_app_run_loop()`. |
| `components/board_hal/` | 零平台私有依赖的轻量硬件抽象层与单帧脏区合并刷屏（Coalesced Paint）契约。/ Platform-independent `board_hal.h` and Coalesced Paint contract. |
| `components/picopure_core/` | 硬件无关核心引擎（MIT）：8MB PSRAM 静态池划分、4bpp 画布与二维码、字体流式渲染与合成加粗、W3C `CLReq` 中文排版、8 格式流式阅读引擎（TXT/EPUB/MD/MOBI/FB2/CBZ/HTML/RTF）、智能选句摘录与 `ORD-1` 开放阅读记录/26周热力图、离线 `.pdict`/StarDict 词典、`.cov` 线装书封与双备份存储、四主视图状态机。/ Hardware-agnostic MIT core: 8MB PSRAM arenas, 4bpp canvas & QR, streamed fonts & synthetic bold, W3C `CLReq` CJK typesetter, 8-format streaming reader, smart sentence excerpts & `ORD-1` reading stats/26-week heatmap, offline dictionary, `.cov` covers & dual-backup session store, and 4-view UI state machine. |
| `boards/read_pico_hal/` | 小纸 Pico 真机 `board_hal` 实现：四向 4bpp 旋转推屏、SY7636A 实时温补与刷完即断高压、三键/触控手势识别、按需双码无线传书管理台（5 分钟闲置自关）、TinyUSB MSC 免拔卡 U 盘、本地 `/sdcard/update.bin` 离线 OTA 与出厂 VCOM 标定拦截页。/ Read Pico ESP32-S3 `board_hal` backend: 4-way 4bpp rotation, SY7636A thermal LUT & immediate HV power-off, touch/key recognizer, on-demand QR Wi-Fi portal, TinyUSB MSC, offline OTA, and factory VCOM gate. |
| `host_sim/` | 跨平台宿主机模拟器（支持可选 SDL2 桌面窗口及零依赖 CLI 脚本与 `.pgm` 灰阶帧导出）。/ macOS/Linux host simulator (optional SDL2 window + zero-dependency CLI & `.pgm` frame exporter). |
| `assets/` | 打包进只读 `assets` LittleFS 分区的内置资产：`builtin_subset.ttf`、`gbk_to_ucs2.bin`、`welcome_guide.epub`、`portal_ui.html.gz`、`starter_dict.pdict`。/ Built-in assets packed into the read-only `assets` LittleFS image. |
| `tools/` | 可复现资产构建脚本（`gen_*.py`、`build_dict.py`）、合并固件打包器（`build_firmware.py`）、原厂备份脚本（`backup_stock_flash.sh`）与宿主回归测试套件（`run_picopure_host_tests.sh`）。/ Asset generators, firmware packager, flash backup helper, and host regression test suite. |
| `components/read_pico/` | 官方板级 BSP：I2C、EPD 板定义与扫描时序、TF 卡、蜂鸣器、Zbit flash HPM。/ Official board BSP. |
| `components/read_pico_pmu/` | CW32L010 协议主机端。线格式在 `read_pico_pmu_protocol.h`。/ CW32L010 PMU protocol host. |
| `components/epdiy/` | 上游裁剪 fork（LCD 并口路径，LGPL-3.0-or-later）。不要为注释去改它。/ Trimmed upstream fork. Do not touch it for comment cleanup. |
| `components/cst836u/` `sc7a20h/` `fca9555/` `sy7636a/` `pwm_audio/` | 板载外设芯片驱动。/ Onboard peripheral chip drivers. |
| `components/e0470_epaper_waveform/` | 面板波形与裁剪。`waveforms/*.h` 是数据表，勿手改。/ Panel waveforms and trimmers. |
| `docs/01..05-*.md` `docs/READING_DATA_SPEC.md` `docs/interactive-spec.html` | 墨简 PicoPure 完整五卷工程设计规格书、`ORD-1` 跨固件开放阅读数据规范与交互原型。/ Five-part PicoPure engineering design spec, `ORD-1` open reading data spec, and interactive HTML reference. |
| `docs/CHANGELOG.md` `docs/WEB_FLASHER.md` `web/` | 版本变更、WebSerial 向导式刷机说明与前端（含 `0x303A` 端口过滤、设备核验、双安装模式与五阶段进度条）。/ Changelog, guided WebSerial flasher guide, and static installer page. |

### 文档交付边界 / Documentation delivery boundary

对外交付功能实现、可复跑测试、功能说明及必要的维护契约。功能变化只在 `docs/CHANGELOG.md` 按版本轻量记录；代码演进由 Git 管理，不另建逐任务变更账本。
Deliver implementation, reproducible tests, feature documentation and necessary maintenance contracts. Summarize feature changes only in `docs/CHANGELOG.md`; Git owns code history, not per-task ledgers.

计划、检查点、过程审查、验收结果和调试日志在 `docs/local/` 或被忽略的构建目录内部闭环，不加入提交。只有需要交接未完功能或责任时才按 `docs/HANDOFF.md` 提供最小必要摘要；本机账本仍不入库。
Keep plans, checkpoints, review records, acceptance results and debug logs in ignored `docs/local/` or build directories. Use `docs/HANDOFF.md` for minimal necessary handoffs; the local ledger remains untracked.

## 四主视图与 `board_hal` 契约 / Four-View & `board_hal` Contract

墨简严禁引入九宫格桌面、多级嵌套滚动菜单或常驻后台联网任务。全系统围绕四个主视图及轻量半屏浮层运作（定义见 [`components/picopure_core/include/pp_app.h`](components/picopure_core/include/pp_app.h) 与 [`components/board_hal/include/board_hal.h`](components/board_hal/include/board_hal.h)）：

PicoPure strictly forbids app-launcher bloat, nested scrolling menus, and background radios. The system centers on four primary views and lightweight half-screen popovers:

1. `PP_VIEW_LIBRARY`：本地文件夹与分页书架（置顶继续阅读大卡片 + 96×132 `.cov` 中式线装书封）。/ Local folder & paginated bookshelf with top Resume card and `.cov` thread-bound covers.
2. `PP_VIEW_READER`：96% 屏占比沉浸阅读页（W3C `CLReq` 精排 + 4px 底沿章节刻度进度条）。/ 96% screen-ratio immersive reader with `CLReq` typesetting and 4px Plato chapter tick bar.
3. `PP_VIEW_READER_MENU` + `PP_VIEW_FONT_SETTINGS`：半屏阅读快捷浮层与上预览下双签无滚动字体精调面板（支持页内脚注 `PP_VIEW_FOOTNOTE_POPOVER`、离线查词 `PP_VIEW_DICT_POPOVER`、横屏看图灯箱 `PP_VIEW_IMAGE_LIGHTBOX` 与整页目录 `PP_VIEW_TOC`）。/ Half-screen reader sheet, live-preview dual-tab font panel, inline footnote/dictionary popovers, landscape Lightbox, and TOC.
4. `PP_VIEW_SETTINGS` + `PP_VIEW_SLEEP`：单页 6 项极简设置（含按需双码无线传书 `PP_VIEW_WIFI_TRANSFER`、USB U 盘 `PP_VIEW_USB_MSC`、本地离线升级）与零功耗防误触深睡锁屏（含 `<=3%` 低电双备份安全关断 `PP_VIEW_LOW_BATTERY_CUTOFF`）。/ Single-page 6-item settings (on-demand QR Wi-Fi transfer, USB MSC, local OTA) and zero-power pocket-safe sleep.

核心工程约束：
- **单帧脏矩形合并（Coalesced Paint）**：每轮事件在 `pp_canvas_begin()` → 绘制 → `pp_canvas_commit(mode)` 中合并为单次面板扫描，并在波形输出结束当刻立即调用 `epd_poweroff()` 关断 SY7636A 高压轨。/ Every UI update coalesces dirty rects into a single panel refresh and calls `epd_poweroff()` immediately afterward.
- **全局逃生红线**：除书架自身（长按 `KEY2` 进设置）外，任意界面长按中间键 `KEY2`（500ms）一键保存进度并直返书架。/ Holding `KEY2` (500ms) from any non-Library screen saves progress and returns straight to `PP_VIEW_LIBRARY`.
- **四向智能按键镜像**：`180°` 左手倒握与 `90°/270°` 横屏握持时，`KEY1`/`KEY3` 自动重映射以顺应物理上下/左右直觉。/ `KEY1`/`KEY3` automatically mirror across `0°/90°/180°/270°` orientations.

## 术语表 / Glossary

| 术语 / Term | 中文 | English |
| --- | --- | --- |
| DU | 快速二值无闪刷新（`EPD_REFRESH_FAST_DU`），纯文字翻页与局部控件点按默认路径。 | Fast non-flashing binary differential update. |
| GC16 | 16 级灰阶全像素清残影刷新（`EPD_REFRESH_FULL_GC16`），切界面、含灰阶插图页与每 N 页定稿使用。 | 16-gray full-pixel flash refresh clearing ghosting. |
| PARTIAL_GC16 | 局部脏矩形 16 灰阶刷新（`EPD_REFRESH_PARTIAL_GC16`），半屏菜单/弹窗叠加使用。 | Partial dirty-rect 16-gray update. |
| Coalesced Paint | 单帧脏区合并提交：同一事件内多次绘制取并集，只触发一次面板扫描并在结束后断高压。 | Union all dirty rects per event into one scan, then power off HV rails. |
| Crash Guard | `RTC_NOINIT` 崩溃守卫：打开损坏书籍或外置字库触发 Panic/WDT 重启后自动回退安全模式。 | `RTC_NOINIT` sentinel entering Safe Mode if opening a corrupt book/font crashes. |
| 冻结 / Frozen | 文件头里的产品与硬件红线决策。agent 不得擅自改行为去“优化”它。 | Product & hardware decisions in file banners. Do not alter without updating the banner and rationale. |
| 软睡 / 深睡 | 关闭 SY7636A、将 CST836U 置入休眠禁触控防口袋误触，仅保留右侧实体电源键唤醒。 | Pocket-safe sleep with EPD rails off and CST836U hibernated; wake via physical Power key only. |
| VCOM | 面板公共电压（出厂写入 CW32L010 PMU，主机开机只读，绝不写死或落 NVS）。 | Panel common voltage calibrated in CW32L010 PMU; host is read-only. |

## 硬约束 / Hard rules

- 对外产品文案：中文用“小纸 Pico”，英文和日文用“Read Pico”；Read/0 仅可作为内部代号保留。三份 README（`README.md`、`README.zh-CN.md`、`README.ja-JP.md`）必须同步更新。/ Public product copy: use “小纸 Pico” in Chinese and “Read Pico” in English and Japanese; reserve Read/0 for internal codename only. Keep all three READMEs synchronized.
- `冻结 / Frozen:` 段落是产品决策，不是建议。改行为前必须先改这段，并说明为什么决策变了。/ A `冻结 / Frozen:` block is a decision, not a hint.
- 面板 VCOM 存在 CW32L010 PMU 里。主机开机读一次，不写 ESP NVS，产品页不提供修改入口；`pp_vcom_gate.c` 是未标定时的唯一出厂拦截页。/ VCOM lives in the PMU. Host reads once; never store in NVS or expose a user UI editor.
- 不要写 SY7636A 的 VCOM / VLDO / 放电 / 延时 / VCOMCTL；每次刷屏完成必须调 `epd_poweroff()`。/ Never write SY7636A registers; always call `epd_poweroff()` after refresh.
- 严禁在开机路径启动 Wi-Fi 或蓝牙；Wi-Fi 仅在 `PP_VIEW_WIFI_TRANSFER` 按需拉起，退出或满 300s 无请求立即物理 `stop + deinit`。/ Zero RF at boot; enable Wi-Fi strictly inside `PP_VIEW_WIFI_TRANSFER` with a 300s auto-off watchdog.
- `sdkconfig.defaults` 的 120 MHz 时序依赖真机 Zbit flash（HPM 表见 `read_pico_flash_hpm.c`）。浏览器发布固件必须使用 `sdkconfig.defaults`，不得使用 `sdkconfig.ci`；`web/manifest.json` 的合并镜像路径须与 `release-firmware.yml` 保持一致。/ Release builds must use `sdkconfig.defaults` and match `web/manifest.json`.
- 不要改 `components/epdiy/**`、`components/picopure_core/vendor/stb_truetype.h`、`components/e0470_epaper_waveform/waveforms/*.h`。/ Do not touch `epdiy` or vendored/generated tables.

## 注释规范 / Comment style

自研代码全仓中英双语。

Every custom comment is bilingual.

文件头：

```c
/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT (or Apache-2.0 for ESP-IDF board glue)
 *
 * 中文：这个文件负责什么、边界在哪。
 *
 * English: what this file owns and where it stops.
 *
 * 冻结：不得做的事。
 * Frozen: things this file must not do.
 */
```

- 头文件公开 API 与 struct 成员用 `///`。/ Public API and struct fields: `///`.
- `.c` 内部用 `//`，不要 `/** */`。/ `.c` internals: `//`, no `/** */`.
- 单行：`// 中文。/ English.`；多行中文一行紧跟英文一行。/ Single-line or paired Chinese + English lines.
- 大 `.c` 用 `/* ---- 区块名 / Section ---- */` 分区。/ Large `.c` files use section banners.
