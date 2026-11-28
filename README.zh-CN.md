# 小纸 Pico 固件 · 墨简 (PicoPure)

**语言:** [English](./README.md) | [简体中文](./README.zh-CN.md) | [日本語](./README.ja-JP.md)

[贡献指南](CONTRIBUTING.md) · [支持](SUPPORT.md) · [安全政策](SECURITY.md) · [行为准则](CODE_OF_CONDUCT.md)

[![License](https://img.shields.io/github/license/MindReset/read_pico_firmware?style=for-the-badge&logo=apache&logoColor=white)](LICENSE)
[![Build](https://img.shields.io/github/actions/workflow/status/MindReset/read_pico_firmware/build.yml?branch=main&style=for-the-badge&logo=githubactions&logoColor=white)](https://github.com/MindReset/read_pico_firmware/actions)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1-E7352C?style=for-the-badge&logo=espressif&logoColor=white)
![Target](https://img.shields.io/badge/target-ESP32--S3-E7352C?style=for-the-badge&logo=espressif&logoColor=white)

小纸 Pico（型号 `RDP-G01-W`）是深圳思维重置科技有限公司出品的 4.7 英寸 313 PPI 单色墨水屏开发板，搭载 ESP32-S3。

本仓库提供随板运行的 **墨简 (PicoPure)** 固件——彻底摒弃桌面宫格与常驻联网冗余，专为小纸 Pico 黄金口袋尺寸打造的**纯粹、零干扰、本地优先中文电子书阅读器固件**：开机 `< 800 ms` 直达上次阅读页，遵循 W3C `CLReq` 中文精排规范，平时射频物理零功耗（`0 mA`），续航以周计。

面向 AI agent 的目录职责、`board_hal` 契约、术语表与注释规范见 [AGENTS.md](AGENTS.md)；完整五卷工程设计规格书见 [docs/](docs/)。

## 官方文档与生态

- [小纸 Pico 官方文档](https://dot.mindreset.tech/docs/read_0)
- [Dot Open Platform](https://github.com/MindReset/dot_open_platform)：探索更多 Dot 硬件资源、引脚表与外壳模型。
- [新开发者上手指南](docs/ONBOARDING.md) · [浏览器刷写与离线升级](docs/WEB_FLASHER.md) · [ORD-1 开放阅读数据规范](docs/READING_DATA_SPEC.md) · [宿主机模拟器说明](host_sim/README.md)

## 硬件规格

| 项目 | 规格 |
| --- | --- |
| 主控 | ESP32-S3，16 MB Flash（Zbit HPM）+ 8 MB Octal PSRAM，均运行于 120 MHz |
| 屏幕 | 4.7 寸单色墨水屏（`E0470A01`），1216 × 684（313 PPI），16 级灰阶，16-bit LCD 并口驱动 |
| 屏电源 | SY7636A（含实时环境温度采样温补；每次刷屏结束当刻立即关断高压轨防漏电与泛灰） |
| 电源管理 | CW32L010（自定义 I2C 协议 `0x2A`：电量/电压、充放电、硬件 RTC、出厂 VCOM 存储与临界断电） |
| 触控与按键 | CST836U 两点电容触控 + 屏下三颗电容键（`KEY1` / `KEY2` / `KEY3`）+ 右侧实体电源键 |
| IO 扩展 | FCA9555（`INT#` 接 GPIO41 作浅睡唤醒源，负责屏控制脚与 TF 卡在位检测） |
| 存储 | TF 卡（1-bit SDMMC `/sdcard`）+ 芯片内置 LittleFS（只读 `assets` 与抗掉电 `lfs_state`） |
| 其它 | SC7A20H 加速度计与 GPIO2 无源蜂鸣器（阅读态默认彻底断电静默，零额外待机电流） |

## 墨简 (PicoPure) 核心特性

| 维度 | 能力概览 |
| --- | --- |
| 四主视图纯粹交互 | 全系统围绕四个核心视图运作：**本地书架（`VIEW_LIBRARY`）**、**沉浸阅读页（`VIEW_READER`，96% 屏占比）**、**阅读半屏菜单、字体面板与选句/统计面板（`VIEW_READER_MENU` / `VIEW_FONT_SETTINGS` / `VIEW_READING_STATS`）**、**单页 6 项极简设置与零功耗深睡（`VIEW_SETTINGS` / `VIEW_SLEEP`）**。任意非书架界面长按 `KEY2`（500 ms）一键保存进度并直返书架。 |
| W3C `CLReq` 中文精排 | 段首标准两格缩进（自动清洗野生空格杜绝四格缩进）、标点避头尾回溯与微两端对齐、连续全角标点半宽挤压（Yakumono Tsume）、中西文与数字 `0.22em` 盘古呼吸间距、`——`/`……` 原子保连不折断、四向旋转（`0°/90°/180°/270°`）智能按键镜像及 `1216 × 684` 横屏双栏古籍书页。 |
| 8 大电子书格式直读 | 原生流式支持 **EPUB 2/3 与 KePub**（`.epub`）、**TXT**（`UTF-8` / `GB18030` / `UTF-16` 秒开、硬回车重接与正则目录）、**Markdown**（`.md` / `.markdown`，含 YAML 头信息）、**Mobipocket**（`.mobi` / `.azw` / `.prc` 无 DRM PalmDOC LZ77 解压与 EXTH 元数据）、**FictionBook**（`.fb2` / `.fb2.zip`，含注释与内嵌图）、**CBZ 漫画**（`.cbz` 自然序分页）、**HTML**（`.html` / `.htm`）与 **RTF**（`.rtf`），具备 `>= 48 × 48 px` 页内免跳注释、`Jump Back` 撤回、`4bpp`/`1bpp` 抖动插图与 `1x`/`2x` 看图灯箱。 |
| 智能选句与 `ORD-1` 阅读记录 | 阅读页智能识别完整自然句，支持「上一句 / 下一句 / 前后扩句 / 选整段」微调，保存后正文自动回显 `1px` 铅笔下划线并配备机身摘录簿一键跳回原文；支持记录单书进度、今日与累计阅读时长、连续打卡天数与**近 26 周（182 天）5 阶灰阶阅读热力图**（可设为零功耗休眠锁屏），全量纯文本落盘 `/sdcard/ReadingData/`，遵循跨固件互通的 [`ORD-1` 开放阅读数据规范](docs/READING_DATA_SPEC.md) 并同步生成 `/sdcard/读书摘录.md`。 |
| 专业字库、词典与安全护航 | 支持流式挂载 `/sdcard/Fonts` 下最高 35 MB 的 `.ttf` / `.otf` / `.ttc` 字库（2 MB 静态池按需读轮廓）、4 档不变字宽合成加粗与 4 档黑度/二值化；`< 3 ms` 离线 `.pdict` / StarDict 查词（含英文词形还原）；支持免驱 `TinyUSB MSC` U 盘、按需双二维码无线管理台（平时 `0 mA`，5 分钟闲置自关）、`96 × 132` 线装书封 `.cov`、双备份会话、`RTC_NOINIT` Crash Guard、`<= 3%` 低电关断与 `/sdcard/update.bin` 离线升级。 |

## 刷写、编译与桌面模拟器

### 1. 向导式浏览器刷机与本地离线升级

使用桌面版 Chrome 或 Edge 打开 [小纸 Pico · 墨简 (PicoPure) 在线刷机页](https://zackerywong233.github.io/read_pico_firmware/)，按三步完成串口过滤识别（默认仅显示小纸 Pico `0x303A` 设备并核验 `ESP32-S3` / Flash / MAC）、选择**全新安装（擦除内置存储）**或**保留设置升级**（跳过 `nvs` 与 `lfs_state`）及自动复位启动；TF 卡内文件与主板 CW32L010 PMU 中的出厂校准 VCOM 均不受影响。后续升级无需再连电脑网页：将新版 `update.bin`（或 `pico-os-app.bin`）放入 TF 卡根目录并在「设置 → 离线升级」点按即可更新。详见 [浏览器刷写与离线升级](docs/WEB_FLASHER.md)。

### 2. ESP-IDF v6.1 真机编译

需要 ESP-IDF v6.1（`components/read_pico/read_pico_flash_hpm.c` 依赖 v6 提供的 `esp_flash_chips/spi_flash_override.h`）。

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

`sdkconfig.defaults` 针对板载 Zbit 芯片配置了 120 MHz Flash HPM 与 120 MHz Octal PSRAM 时序；`sdkconfig.ci` 仅用于 CI 编译检查，切勿作为发布固件配置。

### 3. macOS / Linux 宿主机模拟器与全栈回归测试

`board_hal` + `picopure_core` 全部代码可在 macOS / Linux 原生编译运行，无需物理开发板即可调试排版与交互：

```sh
# 一键编译并运行 C + Python 全栈回归测试（189 项断言）与模拟器冒烟测试
bash tools/run_picopure_host_tests.sh

# 或通过 CMake 构建（若系统已安装 SDL2 将自动开启桌面交互窗口）
cmake -B host_sim/build host_sim && cmake --build host_sim/build
./host_sim/build/picopure_sim
```

## 仓库目录结构

```text
main/
  app_main.c            ESP32-S3 启动入口：Crash Guard、BSP 初始化、PMU VCOM、OTA 校验与主循环
boards/
  read_pico_hal/        小纸 Pico 真机 board_hal：四向 4bpp 推屏、温补断高压、无线管理台、USB MSC、OTA
components/
  board_hal/            跨平台轻量硬件抽象层与单帧脏区合并刷屏契约
  picopure_core/        MIT 核心引擎：PSRAM 静态池、CLReq 排版、字体、TXT/EPUB、词典、线装书封与四视图
  read_pico/            官方板级 BSP：I2C、EPD 时序、TF 卡、蜂鸣器、Zbit Flash HPM
  read_pico_pmu/        CW32L010 PMU 协议主机端
  epdiy/                裁剪至 LCD 并口路径的墨水屏渲染驱动（LGPL-3.0-or-later）
  e0470_epaper_waveform/ 面板波形表与裁剪函数
  cst836u/ sc7a20h/ fca9555/ sy7636a/ pwm_audio/   板载外设芯片驱动
host_sim/               macOS/Linux 桌面模拟器（SDL2 交互窗口 + 零依赖 CLI / PGM 导出）
assets/                 内置 LittleFS 资产（子集字库、GBK 映射表、上手手札 EPUB、无线管理页、基础词典）
tools/                  资产生成脚本、整包固件打包工具、原厂备份脚本与宿主回归测试套件
docs/                   墨简五卷工程规格书、新开发者上手指南、浏览器刷机文档与版本变更
```

## 引脚表

| 功能 | GPIO |
| --- | --- |
| I2C SCL / SDA | 40 / 39（400 kHz） |
| EPD 数据 D0–D15 | 4–18, 45 |
| EPD XLE / XSTL / XCL / SPV / CKV | 3 / 46 / 21 / 47 / 48 |
| FCA9555 INT# | 41（浅睡唤醒源） |
| CST836U INT# | 43 |
| SC7A20H INT1 | 1 |
| TF 卡 CLK / CMD / D0 | 38 / 42 / 44 |
| 蜂鸣器 | 2 |

屏电源开关、`XOE`、`MODE`、`VCOM_EN`、`PGOOD`、触摸复位与 TF 卡检测位于 FCA9555 的 Port-0。面板公共电压（VCOM）在出厂时写入 CW32L010 PMU，固件开机只读一次用于配置驱动，绝不在本地 NVS 保存或开放用户修改。

## 致谢与许可

- 板级适配与官方 BSP：Apache-2.0（见 [LICENSE](LICENSE)）；`board_hal` 与 `picopure_core` 核心层：MIT。
- [epdiy](https://github.com/vroland/epdiy)：按本板 LCD 并口路径裁剪的墨水屏驱动 fork，LGPL-3.0-or-later（见 [components/epdiy/LICENSE](components/epdiy/LICENSE)）。
- [stb_truetype 与 stb_image](https://github.com/nothings/stb)（公共领域 / MIT）及 ChaN TinyJPG `tjpgd`（见 [components/picopure_core/vendor/README.md](components/picopure_core/vendor/README.md)）。
- [pwm_audio](https://github.com/espressif/esp-iot-solution/tree/master/components/audio/pwm_audio) 与面板波形表：Apache-2.0。
- 内置界面/兜底字库 `assets/builtin_subset.ttf` 由 `tools/gen_builtin_font.py` 从 Warren2060 的 [ChillDuanSans](https://github.com/Warren2060/ChillDuanSans)（寒蝉端黑体，SIL OFL-1.1）子集化生成；完整字库与原许可证随 [sdcard/fonts/](sdcard/README.md) 提供。

深圳思维重置科技有限公司
