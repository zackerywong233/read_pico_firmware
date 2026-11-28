# 01. 硬件基线与第三方固件开源组件选型

本文档基于 [MindReset Read Pico 官方文档 (`read_0`)](https://dot.mindreset.tech/docs/read_0) 与官方开源仓库 `MindReset/read_pico_firmware`，系统梳理硬件约束边界，并对生态内主流第三方开源固件进行架构拆解，确立本个性化固件的组件复用方案。

---

## 1. Read Pico (`read_0` / `RDP-G01-W`) 硬件基线与开发红线

在进行个性化固件设计前，必须严格对齐底层硬件参数与电气控制约束：

### 1.1 核心硬件参数表

| 模块 | 硬件型号 / 规格 | 接口总线 | 固件开发关键指标 |
| :--- | :--- | :--- | :--- |
| **主控 SoC** | Espressif **ESP32-S3** (双核 Xtensa LX7, 最高 240MHz) | - | 阅读翻页可动态调频至 160/240MHz，静止阅读降频或进 Light/Deep Sleep。 |
| **内置存储** | **16 MB SPI Flash** + **8 MB Octal PSRAM** | Octal SPI (120MHz) | 依赖 ESP-IDF v6.1 的 `spi_flash_override.h` 开启 120MHz 高性能模式（HPM）。 |
| **墨水屏面板** | **4.7 英寸单色电子纸** (`E0470A01`) | 16-bit 并口 (`i80` LCD) | 物理扫描 `1216 × 684`，**竖屏 UI 渲染分辨率为 `684 × 1216`**（约 297 PPI，16 级灰阶）。 |
| **墨水屏供电** | **SY7636A** 专用 EPD PMIC | I2C + `FCA9555` IO 扩展 | 刷屏前开启高压轨并轮询 `FCA9555` 上的 `PGOOD` 信号；刷屏结束立即下电防漏电与烧屏。 |
| **协处理器 PMU** | **CW32L010** 独立电源管理芯片 | I2C 自定义协议 | 负责 **2050 mAh** 电池计量、充放电状态、硬件 RTC 时钟、定时唤醒、整机断电及**出厂校准 VCOM 存储**。 |
| **物理电源键** | **机身右侧边框中部实体按键** | PMU / GPIO 唤醒线 | 符合右手单手握持大拇指自然落点：短按进入/唤醒休眠锁屏，长按 3 秒整机断电关机。 |
| **触控与电容键** | **CST836U** 电容触控芯片 | I2C + INT 中断唤醒 | 支持两点触控 + **下巴 3 颗电容触控键 (`KEY1~3`)**；Light Sleep 下支持中断秒醒，Deep Sleep 下主动休眠防口袋误触（仅实体电源键唤醒）。 |
| **外部存储** | **MicroSD (TF) 卡槽** | 1-bit SDMMC + 插入检测 | 最大支持 512GB（`FAT32` 文件系统），卡检测引脚挂载于 `FCA9555` IO 扩展器。 |
| **辅助传感器** | **SC7A20H** 三轴加速度计 + 无源蜂鸣器 | I2C / LEDC PWM | 纯本地专注阅读固件中**默认休眠加速度计与关闭蜂鸣器**，减少中断干扰与待机电流。 |
| **数据与调试口** | **USB Type-C** | USB Serial/JTAG + OTG | 同时支持 Web Serial 网页刷机、`idf.py` 调试日志以及 `TinyUSB MSC` 虚拟 U 盘传书。 |

### 1.2 三条硬件安全红线（必读）

> **⚠️ 红线 1：严禁硬编码墨水屏 VCOM 电压**  
> 每台 Read Pico 在出厂时已将面板专属校准的 VCOM 值写入 `CW32L010` PMU。固件启动初始化 `SY7636A` 时，**必须调用 `read_pico_pmu` 接口读取出厂 VCOM 值**并写入 PMIC，严禁写死固定电压（如 `-1.50V`），否则会导致灰阶发白、残影加重甚至损伤面板。

> **⚠️ 红线 2：每次刷屏后必须关闭 SY7636A 高压输出**  
> 16-bit 并口刷屏完成后（无论 `GC16` 全刷还是 `DU` 快刷），必须在 `epd_poweroff()` 中及时拉低供电使能，防止墨水屏电泳微胶囊长期处于偏置电场造成不可逆极化，同时将静态待机功耗压至最低。

> **⚠️ 红线 3：ESP-IDF 版本锁定 v6.1+**  
> 官方 `components/read_pico/read_pico_flash_hpm.c` 使用了 ESP-IDF v6 引入的 Flash 120MHz HPM 重写接口。自建工程时应保持与官方 BSP 一致的 ESP-IDF v6.1 工具链，避免退回旧版 IDF 导致 PSRAM/Flash 带宽减半。

---

## 2. `read_0` 页面第三方固件生态调研与优劣拆解

结合 `https://dot.mindreset.tech/docs/read_0` 收录的第三方系统及对应 GitHub 开源仓库，各代表性项目的技术特征如下：

| 固件项目 | 开源仓库 / 来源 | 核心亮点 | 本固件的吸收纳入与边界取舍 |
| :--- | :--- | :--- | :--- |
| **原厂演示固件** | `MindReset/read_pico_firmware` | 官方标准硬件驱动层（BSP）、`CW32L010` PMU 协议栈、120MHz HPM、`epdiy` + `e0470` 波形表、内置 `ChillDuanSans` 子集。 | **全量复用底层 `components/` 驱动**；舍弃多页硬件自检 Demo，替换为书架与阅读主状态机。 |
| **CrossMux**<br>*(及衍生 YanReader / CrossLink)* | `0x1abin/crossmux`<br>*(源自 CrossPoint)* | `lib/Epub` 流式单章解析；**CJK 避头尾禁则与连续标点半宽挤压（Yakumono Tsume）**；**固定 UI 字体槽位隔离**；**EPUB 页内脚注弹窗**与摘录导出。 | **全面纳入以上四项排版与阅读机制**，并演进实现纯本地开放规范 [`ORD-1`](./READING_DATA_SPEC.md) 阅读记录与 26 周灰阶热力图；舍弃迷你小应用及专有字包编译强依赖。 |
| **kiikoread** | `wegooo-cell/read-pico-reader` | 原生 ESP-IDF v6.1 架构；`/Fonts` 标准字体即插即用；**版式先局部预览退出才重排**；**合并刷屏（Coalesced Paint）**；**无图 TXT 自动生成极简书封缓存**；**保留当前页透明徽标休眠**；`build_firmware.py` 打包脚本。 | **全面纳入以上六项交互巧思、缓存机制与 Web 刷机打包链路**；裁剪常驻 Wi-Fi 后台，改为平时彻底断电的按需扫码管理台 + USB U 盘双通道。 |
| **Folio / Just Read / PageRest** | `read_0` 社区合作固件 | 极简主义墨水屏留白比例、无干扰沉浸翻页与本地读书摘录整理。 | **纳入一键导出本地 `/sdcard/读书摘录.md` 能力与极简视觉留白规范**；舍弃在线微信读书登录同步。 |

> **开源合规说明**：生态内部分采用 `GPL-3.0-or-later` 强传染性协议的第三方项目已在本设计中**彻底排除**，不引用其源码与专属机制，确保本固件全栈保持 MIT / Apache-2.0 / Public Domain（底层 `epdiy` 为 LGPL-3.0）的清晰合规边界。

---

## 3. 开源组件选型矩阵（BOM 清单）

遵循“**底层稳健不造轮子、核心排版轻量可控、零重型 GUI 框架拖累**”的原则（直接在 `8MB PSRAM` 的 4bpp 灰阶帧缓冲上合成绘制极简 UI，配合帧事务合并刷屏），最终确立开源组件组合如下：

| 层次 | 选型组件 | 参考来源 / 仓库 | 开源许可证 | 集成方式与职责说明 |
| :--- | :--- | :--- | :---: | :--- |
| **板级驱动 (BSP)** | `read_pico` + `read_pico_pmu` | `MindReset/read_pico_firmware` | Apache-2.0 / MIT | 负责 I2C、120MHz Flash/PSRAM、1-bit SDMMC、CW32L010 电量/RTC/VCOM 读取。 |
| **墨水屏渲染驱动** | `epdiy` (定制版) + `e0470_epaper_waveform` | `MindReset/read_pico_firmware` | LGPL-3.0 / MIT | 驱动 `1216×684` 16-bit 并口屏幕，配合自研帧合并提交器（Coalesced Paint）调度 `GC16` 与 `DU` 波形。 |
| **外设芯片驱动** | `cst836u` + `fca9555` + `sy7636a` | `MindReset/read_pico_firmware` | MIT / Apache-2.0 | 触控坐标与底部三键采集、EPD 高压时序安全控制、TF 卡热插拔检测。 |
| **轻量硬件抽象层** | 自研 `board_hal` (`boards/read_pico` + `host_sdl2`) | 自研 + 参考 `kiikoread` `boards/` 目录分层 | MIT | 隔离硬件 I/O，同时支持 ESP32-S3 真机编译与 macOS/Linux SDL2 桌面端秒级排版预览。 |
| **USB 免拔卡传书** | `esp_tinyusb` (MSC) | Espressif 官方组件注册表 | Apache-2.0 | 在设置页开启“USB 传书模式”时，将 1-bit SDMMC 扇区直接映射为电脑端标准 U 盘。 |
| **字体光栅化引擎** | `stb_truetype.h` + 内置 `builtin.ttf` | `nothings/stb` + 官方 `ChillDuanSans` 子集 | Public Domain / OFL | 支持 `.ttf/.otf/.ttc` 字体集解析、中文名读取、**UI 字体槽位隔离、4 档合成加粗与 4 档 Gamma/二值黑度**及三级缺字回退。 |
| **压缩包流式读取** | `miniz` | ESP-IDF 内置 ROM / `richgel999/miniz` | MIT | 按需流式解压 EPUB 单个 `.xhtml` 章节文件至 PSRAM，内存峰值 < 512KB。 |
| **轻量 XML/XHTML 解析** | `yxml` 或 `tinyxml2` | 参考 `0x1abin/crossmux` 流式解析思路 | MIT / Zlib | 解析 `container.xml`、`content.opf`、`toc.ncx` 目录树，并提取 XHTML 正文段落与**页内脚注锚点（Footnote Popover）**。 |
| **中文编码与封面生成** | 自研 `cjk_encoding` + `cover_gen` | CP936 表 + 参考 `kiikoread` 确定性封面思路 | MIT | UTF-8/GB18030 流式零拷贝解码；为无图 TXT/EPUB 自动生成极简中式线框封面并缓存至 TF 卡。 |
| **本地离线词典数据与引擎** | 自研 `pdict` 二分查词器 + 开源词库 | `pwxcoo/chinese-xinhua` + `skywind3000/ECDICT` | MIT | 零 GPL 依赖；支持紧凑 `.pdict` 与未压缩 StarDict `.idx/.dict`，免分词正向最大匹配 `<3ms` 查字词成语。 |
| **扫码传书与二维码生成** | `esp_http_server` + `qrcodegen` | Espressif 内置 + `nayuki/QR-Code-generator` | Apache-2.0 / MIT | **仅进入无线传书页时按需上电**；墨水屏离线生成双二维码，手机扫码即传书籍/字体/词典、管理目录与下载摘录。 |
| **插图解码与墨水屏抖动** | `JPEGDEC` + `PNGdec` + 渐进式回退 | `bitbank2/JPEGDEC` & `PNGdec` + `stb_image` | Apache-2.0 / PD | ESP32-S3 SIMD 加速 DCT `1/2~1/8` 硬件级下采样 + `FOUR_BIT_DITHERED` 抖动，自动渲染 EPUB 行内/独页插图并支持点击横屏看大图。 |
| **抗掉电内部文件系统** | `esp_littlefs` (`littlefs`) | `littlefs-project/littlefs` (`joltwallet`) | BSD-3-Clause | 替代传统易损 SPIFFS，利用写时复制（COW）机制存储内置资产与阅读会话双备份，电池耗尽断电零损坏。 |
| **打包与网页刷机** | `tools/build_firmware.py` + `ESP Web Tools` | 参考 `wegooo-cell/read-pico-reader` | MIT / Apache-2.0 | 自动合并引导区、分区表、应用与 `LittleFS` 资产分区为单文件 `full.bin`，支持浏览器一键刷机。 |

---

## 4. 功能边界裁剪表（做减法的艺术）

为了确保固件包体积小（`< 1.8MB`）、冷启动快（`< 800ms` 进入上次阅读页）、续航极致（平时射频彻底断电，纯待机数周），明确划定**做什么**与**不做什么**：

### ✅ 核心必做（In Scope）
1. **本地文件树浏览与极简自动书封**：支持 `/sdcard/Books` 多级中文文件夹浏览；针对无封面的 TXT/EPUB 自动生成雅致的**确定性极简线框书封**并缓存，装点置顶「继续阅读」卡片与锁屏。
2. **TXT 极致体验（含硬回车智能重接）**：支持百兆级 `.txt` 秒开、UTF-8/GBK/GB18030 无感识别、正则目录提取，并启发式**自动合并老旧 TXT 的硬回车断行**。
3. **EPUB 图文混排自动加载、页内脚注与离线词典**：支持 EPUB 2/3 流式排版、**页面插图自动流式缩放与 16 灰阶抖动展示（含图注同页保持、含图页自动切 `GC16` 刷新、轻触插图横屏高清查看）**、点击 `[注1]` 呼出脚注卡及长按汉字查离线词典。
4. **W3C `CLReq` 出版级中文排版与字体设置**：严格实现**标点避头尾 + 连续标点半宽挤压 + 中西文“盘古之白” `0.22em` 自动微间距 + 固定 UI 字体槽位隔离 + 底沿 `4px` 章节微刻度进度条**；支持 `.ttf/.otf/.ttc` 中文名识别、三级缺字回退、4 档合成加粗、4 档 Gamma/二值黑度与 3 组快捷预设。
5. **智能选句摘录与 `ORD-1` 纯本地阅读记录（含 26 周热力图）**：阅读页自动识别自然句并支持扩句微调，一键追加写入 `/sdcard/读书摘录.md`，同时按跨固件开放规范 [`ORD-1`](./READING_DATA_SPEC.md) 在 `/sdcard/ReadingData/` 持久化逐书进度、活跃阅读时长、连续天数与近 26 周（182 天）5 阶灰阶阅读热力图（支持机身双签专页查看，并可设为零功耗休眠锁屏）。
6. **定格当前阅读页休眠与合并刷屏**：支持按右侧中部电源键**保留当前正文页并叠加微型休眠角标（或透明 PNG）**零耗电常显；全界面采用**合并帧刷屏（Coalesced Paint）**消除分步闪烁。
7. **电脑 USB U 盘 + 克制版手机扫码无线文件管理**：平时 Wi-Fi 100% 物理断电；按需在设置页开启“手机无线传书”时，墨水屏展示二维码，手机扫码即可在浏览器上传书籍/字体/词典、新建/整理文件夹与下载摘录，退出或闲置 5 分钟立即断电回收内存。
8. **开箱零门槛引导与工业级异常防护**：内置《墨简·上手手札.epub》微书（无卡可玩）+ 首启单屏导览蒙版 + 空卡自动建目录；支持**跳转撤回后悔药（Jump Back）**与**0°/90°/180°/270° 四向横竖屏旋转（含横屏侧握柄双栏书页）**；具备 **`RTC_NOINIT` 坏书/坏字体防无限重启安全模式**、**深睡仅电源键防包内误触唤醒**、**`3%` 临界低电双备份落盘关机**与 **`SY7636A` 环境温度波形补偿**。

### ❌ 明确不做（Out of Scope）
1. **不内置常驻后台 Wi-Fi、在线书城、云账号同步（如 WebDAV/微信读书登录）与墨水屏虚拟键盘配网**（彻底杜绝待机偷跑电量与墨水屏打字折磨）。
2. **不内置蓝牙翻页器/蓝牙键盘与手写/拼音输入法**（专注机身电容三键 + 触屏单手握持翻页）。
3. **不内置重型漫画阅读器、PDF 重排、小游戏与天气番茄钟**（保持核心阅读链路纯粹克制；阅读记录与 26 周热力图仅以零后台开销的纯本地 `ORD-1` 专页与可选休眠锁屏样式提供，不弹窗、不打断纸书阅读心流）。

---

> 🏠 [返回总览 README](../README.md) ｜ 下一篇：[02. 极简界面与操作逻辑规范 ▶](./02-ui-and-interaction-spec.md)
