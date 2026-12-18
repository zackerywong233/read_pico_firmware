# 小纸 Pico · 墨简 (PicoPure) 开发者上手指南 / Developer Onboarding

本文面向第一次接触本仓库的人类开发者与 AI agent。读完后即可在本地运行宿主机模拟器与全栈回归测试、理解双端共享架构、使用 ESP-IDF v6.1 编译烧写，并守住硬件与许可红线。

This guide prepares first-time human developers and AI agents to run the host simulator and regression suite locally, navigate the dual-target architecture, build/flash with ESP-IDF v6.1, and respect all hardware red lines.

> 权威来源优先级 / Source of truth, in order:
> 1. 代码文件头里的 `冻结 / Frozen:` 段落（产品与硬件红线决策）
> 2. [AGENTS.md](../AGENTS.md)（规则、契约、术语表、注释规范）
> 3. 五卷工程规格书：[01](01-hardware-and-ecosystem.md) · [02](02-ui-and-interaction-spec.md) · [03](03-system-architecture.md) · [04](04-local-files-and-cjk-engine.md) · [05](05-build-flash-and-roadmap.md)
> 4. 本文与三语 README（[README.md](../README.md) / [README.zh-CN.md](../README.zh-CN.md) / [README.ja-JP.md](../README.ja-JP.md)）

---

## 1. 项目定位与对外命名红线 / Project Scope & Naming

- **硬件产品**：小纸 Pico（英文/日文文案写 **Read Pico**；型号 `RDP-G01-W`；内部代号 `Read/0` 仅限内部历史链接使用，不得出现在对外产品文案）。三份 README 改动时必须同步。
- **固件名称**：墨简（英文/日文辅名 **PicoPure**）—— 纯粹、零干扰、本地优先的中文电子书阅读器固件。
- **许可证分层**：板级适配与官方 BSP 为 Apache-2.0，`components/board_hal` 与 `components/picopure_core` 为 MIT，`components/epdiy` 为 LGPL-3.0-or-later，内置与附带寒蝉端黑体为 SIL OFL-1.1。

---

## 2. 双端共享架构与 16 MB 分区表 / Dual-Target Architecture & Partitions

### 2.1 源码分层

- `components/board_hal/include/board_hal.h`：不含任何 `esp_*.h` 的纯 C11 硬件抽象层与单帧脏矩形合并刷屏（Coalesced Paint）契约。
- `components/picopure_core/`：100% 跨平台共用的核心层：
  - `memory/pp_arena.c`：开机一次性切分 8 MB Octal PSRAM 静态大缓存池（2 MB 字库流、2 MB 4bpp 字形 LRU、1 MB 章节文本、512 KB EPUB 解压、512 KB 插图解码），运行期翻页零 `malloc/free` 碎片。
  - `gfx/`：4bpp 画布原语、零堆分配 QR 编码器、流式 `.ttf/.otf/.ttc` 字体引擎（4 档不改 `advance_x` 合成加粗 + 4 档黑度/二值化）、256 字节插图头预探与 Floyd-Steinberg / Atkinson 抖动管线。
  - `cjk/`：`UTF-8` / `GB18030` / `UTF-16` 编码自动探测与流式解码、W3C `CLReq` 避头尾回溯与微两端对齐、连续标点半宽挤压、`0.22em` 盘古间距、横屏双栏排版。
  - `formats/pp_book.c`：8 大电子书格式流式引擎（TXT、EPUB 2/3、Markdown、无 DRM MOBI/AZW/PRC PalmDOC LZ77、FB2/FB2.ZIP、CBZ 漫画、HTML、RTF），统一收敛至静态 PSRAM 池并支持页内脚注与 `Jump Back` 撤回锚点。
  - `dict/pp_dict.c`：`.pdict` 与未压缩 StarDict 二分查找 + 中文 4→1 字正向最大匹配 + 英文词形还原。
  - `storage/pp_store.c`：96×132 中式线装书封 `.cov` 生成缓存、阅读锚点双备份（SD `.pos` + LittleFS `last_session.bin`）、遵循 [ORD-1 开放规范](READING_DATA_SPEC.md)（`/sdcard/ReadingData/`）的逐书进度/阅读时长/26周热力图与结构化句子摘录引擎。
  - `ui/pp_app.c`：四主视图及智能选句/阅读记录半屏专页状态机、四向旋转按键镜像、300s 无线超时看门狗与 `<= 3%` 低电安全关断。
- `boards/read_pico_hal/`：ESP32-S3 真机 `board_hal` 实现（四向 4bpp 同步推屏、SY7636A 温补与刷完即断高压、扫码无线管理台、TinyUSB U 盘、离线 OTA、出厂 VCOM 拦截标定页）。
- `host_sim/`：macOS / Linux 桌面模拟器（支持可选 SDL2 窗口及零依赖 CLI 脚本与 `.pgm` 导出）。

### 2.2 16 MB Flash 分区表（`partitions.csv`）

| 名称 | 类型 / 子类型 | 偏移 | 大小 | 说明 |
| --- | --- | --- | --- | --- |
| `nvs` | data / nvs | `0x009000` | 24 KB | 仅存按需 Wi-Fi 凭据与校准参数（绝不存 VCOM） |
| `otadata` | data / ota | `0x00F000` | 8 KB | 双槽 OTA 状态与自动回滚标记 |
| `phy_init` | data / phy | `0x011000` | 4 KB | RF PHY 校准表 |
| `ota_0` | app / ota_0 | `0x020000` | 3 MB | 主固件槽位 |
| `ota_1` | app / ota_1 | `0x320000` | 3 MB | 备用离线升级槽位（`/sdcard/update.bin` 写入目标） |
| `assets` | data / littlefs | `0x620000` | 2 MB | 只读内置资产（子集字库、GBK 表、上手手札、网页、词典） |
| `lfs_state` | data / littlefs | `0x820000` | 512 KB | 抗掉电写时复制状态区（`config.json` 与 `last_session.bin`） |
| `coredump` | data / coredump | `0x8A0000` | 64 KB | 异常现场转储 |

---

## 3. 本地开发、测试与固件编译 / Local Testing & Firmware Build

### 3.1 零 ESP-IDF 本机极速回归验证（日常修改必跑）

无需安装 ESP-IDF 或 CMake，直接用系统 `clang` / `gcc` 与 `python3` 一键验证全部核心模块与打包逻辑：

```bash
bash tools/run_picopure_host_tests.sh
```

若修改了 UI 字符串，先运行 `python3 tools/gen_builtin_font.py` 重新生成 `assets/builtin_subset.ttf`，再执行回归测试确认无缺字与超预算。

### 3.2 ESP-IDF v6.1 容器或真机编译

必须固定使用 **ESP-IDF v6.1**（如官方镜像 `espressif/idf:v6.1`，切勿使用 `latest`）：

```bash
docker run --rm -v "$PWD":/w -w /w espressif/idf:v6.1 \
  bash -lc '. /opt/esp/idf/export.sh && idf.py set-target esp32s3 && idf.py build'
```

烧写时务必按 `build/flash_args` 写入（`esptool --chip esp32s3 -p <PORT> -b 460800 --before default-reset --after hard-reset write-flash '@flash_args'`），或使用 `tools/build_firmware.py` 生成从 `0x0` 起始的合并镜像。刷前建议先用 `tools/backup_stock_flash.sh` 备份原厂 16 MB 完整镜像。

---

## 4. 硬件与工程红线清单 / Hardware & Engineering Checklist

提交前逐项核对：

- [ ] **VCOM 红线**：仅开机从 CW32L010 PMU 读取一次（`read_pico_pmu_vcom_get`），绝不写死固定值、绝不存入 NVS、绝不在设置页开放用户修改；除未标定出厂拦截页 `pp_vcom_gate.c` 外严禁调用 `read_pico_pmu_vcom_set`。
- [ ] **高压断电红线**：不改写 SY7636A 任何电压/延时寄存器；每次帧提交完成必须立即调用 `epd_poweroff()`。
- [ ] **零待机漏电红线**：开机不初始化蓝牙或 Wi-Fi；SC7A20H 与蜂鸣器默认休眠；深睡前必须将 CST836U 置入休眠禁触控防口袋误触，仅保留右侧电源键唤醒。
- [ ] **禁改目录**：不触碰 `components/epdiy/**`、`components/picopure_core/vendor/stb_truetype.h`、`components/e0470_epaper_waveform/waveforms/*.h`。
- [ ] **配置与文案**：不改动 `sdkconfig.defaults` 的 120 MHz / Zbit HPM 关键项；中文写“小纸 Pico”，英日写“Read Pico”，三份 README 同步更新；`bash tools/run_picopure_host_tests.sh` 全部通过。

---

## 5. 多 Agent 交接协议 / Multi-Agent Handoff

跨会话或跨 agent 交接未完成工作时，按 [docs/HANDOFF.md](HANDOFF.md) 模板写入本机未跟踪的 `docs/HANDOFF.local.md`（已由 `.gitignore` 忽略，永不入库）。已完成的功能变更仅在 [docs/CHANGELOG.md](CHANGELOG.md) 按版本简要记录。
