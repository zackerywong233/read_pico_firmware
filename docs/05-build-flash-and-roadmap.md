# 05. 工程脚手架、固件备份与开发路线图

本文档指导开发者如何从零搭建 **墨简 (PicoPure)** 固件工程，包含源码目录规范、**原厂固件安全备份与救砖流程**、编译配置及四阶段交付里程碑。

---

## 1. 推荐项目源码目录树

融合 `MindReset/read_pico_firmware` 的官方 `components/` 驱动与 `kiikoread` (`wegooo-cell/read-pico-reader`) 的 `boards/` + 单文件固件打包工程结构：

```text
picopure-firmware/
├── CMakeLists.txt                  # ESP-IDF v6.1 顶层构建 (含 littlefs_create_partition_image)
├── idf_component.yml               # 引入 joltwallet/littlefs 与 esp_tinyusb 官方组件
├── sdkconfig.defaults              # ESP32-S3 16MB Flash + 8MB Octal PSRAM + 按需射频配置
├── partitions.csv                  # 双 OTA + LittleFS (assets 静态区 + lfs_state 抗掉电区)
├── host_sim/                       # 【桌面极速模拟器】macOS / Linux SDL2 工程
│   ├── CMakeLists.txt              # cmake -B build && cmake --build build
│   └── board_host_sdl2.c           # 684×1216 窗口模拟 + 键盘方向键映射 KEY1/2/3
├── main/
│   ├── CMakeLists.txt
│   └── app_main.c                  # ESP32-S3 硬件启动、VCOM 读取、唤醒源分发入口
├── boards/
│   └── read_pico/                  # [真机板级实现] 对接官方驱动、Coalesced Paint 与 TinyUSB MSC
├── components/
│   ├── read_pico/                  # [直接复用官方] 板级初始化、120MHz HPM、1-bit SDMMC
│   ├── read_pico_pmu/              # [直接复用官方] CW32L010 电源/电量/RTC/VCOM I2C 协议
│   ├── epdiy/                      # [直接复用官方] 16-bit LCD 并口墨水屏驱动
│   ├── e0470_epaper_waveform/      # [直接复用官方] 4.7" 面板专属 GC16/DU 波形表
│   ├── peripherals/                # [直接复用官方] cst836u 触控、fca9555、sy7636a 驱动
│   ├── board_hal/                  # [自研 MIT 抽象层] board_hal.h 接口定义
│   └── picopure_core/              # [纯 C/C++ 核心层 - Host 与 ESP32 100% 共享]
│       ├── gfx/                    # 4bpp 脏矩形合并画布、UI字体槽位隔离、stb_truetype、qrcodegen、JPEGDEC
│       ├── cjk/                    # UTF-8/GB18030 解码、硬回车重接、避头尾与连续标点挤压
│       ├── dict/                   # pdict 与未压缩 StarDict 二分正向最大匹配离线查词器
│       ├── formats/                # txt_stream.c、epub_stream.c (含页内脚注提取弹窗索引)
│       ├── portal/                 # 按需启停的手机扫码局域网/热点传书与文件管理单页 Web 服务
│       ├── storage/                # 确定性极简线框书封生成缓存 (.cov)、读书摘录.md 导出、.pos 锚点
│       └── ui/                     # 书架 / 阅读(含脚注与词典卡) / 快捷浮层与字体专页 / 设置与扫码传书
├── assets/
│   ├── builtin_subset.ttf          # 内置兜底中文字体子集 (源自官方 ChillDuanSans)
│   ├── gbk_to_ucs2.bin             # 64KB GBK/CP936 双字节转 Unicode 紧凑查表文件
│   ├── welcome_guide.epub          # 20KB 3页交互微书《墨简·上手手札》(无卡开机即可体验全部操作)
│   └── portal_ui.html.gz           # <12KB 手机协同无线传书与文件管理响应式单页前端
└── tools/
    ├── backup_stock_flash.sh       # 一键备份 16MB 原厂完整固件脚本
    ├── build_dict.py               # 从 chinese-xinhua / ECDICT (MIT) 生成离线词典包 .pdict
    ├── build_firmware.py           # 参考 kiikoread 合并生成 Web 一键刷机包 full.bin
    └── web_flasher_manifest.json   # ESP Web Tools 静态网页刷机清单
```

---

## 2. 动手前必做：备份原厂固件与救砖指南

根据 `https://dot.mindreset.tech/docs/read_0` 及第三方固件社区最佳实践，首次向 Read Pico 刷入自定义固件前，**务必完整备份一份本机 16MB 原厂 Flash 镜像**（内含原厂分区及配置备份）：

### 2.1 备份整机 16MB 原厂固件
将 Read Pico 通过具备数据传输能力的 USB-C 线连接至 Mac（串口名通常为 `/dev/cu.usbmodem*`）：

```bash
# 安装 esptool（若已装 ESP-IDF 可直接使用环境内的 esptool.py）
pip install esptool

# 读取完整 16MB (0x1000000) Flash 并妥善保存至安全目录
esptool.py --chip esp32s3 --port /dev/cu.usbmodem* --baud 921600 \
  read_flash 0x0 0x1000000 read_pico_stock_backup_16mb.bin
```

### 2.2 还原原厂固件 / 强制进入下载模式（救砖）
若开发调试过程中因代码崩溃导致无限重启（Bootloop），无法识别常规串口：
1. **进入硬件 BOOT 下载模式**：保持 USB-C 连接电脑，根据官方恢复指引进入 BOOT 下载模式（或在正常系统中进入 `设置 -> 重启烧录`），此时电脑会稳定枚举出 ESP32-S3 USB JTAG/Serial 端口。
2. **一键刷回原厂备份**：
   ```bash
   esptool.py --chip esp32s3 --port /dev/cu.usbmodem* --baud 921600 \
     write_flash 0x0 read_pico_stock_backup_16mb.bin
   ```
   或者访问 MindReset 官方文档提供的网页端恢复工具 / 编译刷入官方 `MindReset/read_pico_firmware`。

---

## 3. `sdkconfig.defaults` 关键工程配置

为了让 ESP32-S3 发挥 **120MHz Octal PSRAM 满血带宽**，并实现**蓝牙彻底禁用、Wi-Fi 平时零启动仅按需加载**，顶层 `sdkconfig.defaults` 必须包含以下核心项：

```ini
# 目标芯片与主频动态调频 (DFS + Auto Light Sleep)
CONFIG_IDF_TARGET="esp32s3"
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y
CONFIG_PM_ENABLE=y
CONFIG_FREERTOS_USE_TICKLESS_IDLE=y

# 16MB Flash + 8MB Octal PSRAM @ 120MHz
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_ESPTOOLPY_FLASHMODE_QIO=y
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_120M=y
CONFIG_SPIRAM_USE_CAPS_ALLOC=y

# 自定义分区表与 FATFS 中文长文件名支持 (UTF-8 LFN)
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"
CONFIG_FATFS_LFN_HEAP=y
CONFIG_FATFS_MAX_LFN=255
CONFIG_FATFS_API_ENCODING_UTF_8=y

# 蓝牙编译期彻底禁用；Wi-Fi 仅编译保留供“手机扫码传书”专页按需动态 init，平时阅读 100% 断电不启动
CONFIG_BT_ENABLED=n
CONFIG_ESP_WIFI_ENABLED=y
CONFIG_ESP_HTTP_SERVER_ENABLE=y
CONFIG_HTTPD_MAX_REQ_HDR_LEN=1024

# 启用 TinyUSB MSC 供 USB-C 免拔卡 U 盘传书使用
CONFIG_TINYUSB_MSC_ENABLED=y

# 编译优化：速度优先（加速字形光栅化与 miniz 解压）
CONFIG_COMPILER_OPTIMIZATION_PERF=y
```

---

## 4. 双轨开发与打包烧录工作流

### 4.1 日常排版与 UI 开发（桌面模拟器秒级预览）
无需每次修改字距或菜单边距都烧录硬件，直接在 Mac 上运行模拟器：
```bash
cmake -S host_sim -B host_sim/build
cmake --build host_sim/build -j
./host_sim/build/picopure_sim --sdcard ./mock_sdcard
```
- 模拟器操作映射：键盘 `←` / `↓` / `→` 对应 `KEY1` / `KEY2` / `KEY3`（长按超过 `500ms` 触发长按事件），鼠标点击对应 `CST836U` 屏幕触控。

### 4.2 真机编译、串口烧录与单文件 Web 刷机包生成
```bash
# 激活 ESP-IDF v6.1 环境
. $IDF_PATH/export.sh

# 首次设置目标并编译
idf.py set-target esp32s3
idf.py build

# 开发联调：增量烧录并查看串口日志
idf.py -p /dev/cu.usbmodem* flash monitor

# 发布打包：参考 kiikoread 合并 bootloader(0x0) + partition(0x8000) + otadata(0xf000) + app(0x20000) + assets(0x620000)
# 生成可供 ESP Web Tools 浏览器一键刷入的 full.bin 与供 TF 卡离线升级的 update.bin
python3 tools/build_firmware.py --build-dir build --out dist/picopure_v1.0_full.bin
cp build/picopure.bin dist/update.bin
```

对应的 `tools/web_flasher_manifest.json`（供静态网页 `ESP Web Tools` 直接调用一键刷机）：
```json
{
  "name": "PicoPure 墨简 — Read Pico 纯本地中文阅读固件",
  "version": "1.0.0",
  "new_install_prompt_erase": false,
  "builds": [
    {
      "chipFamily": "ESP32-S3",
      "parts": [{ "path": "picopure_v1.0_full.bin", "offset": 0 }]
    }
  ]
}
```

---

## 5. 分阶段实施路线图（Roadmap）

建议按照以下 4 个阶段渐进式推进开发，每个里程碑均可独立交付可用的固件版本：

| 里程碑 | 阶段目标 | 核心交付验收标准 |
| :---: | :--- | :--- |
| **M1**<br>*(第 1 周)* | **硬件点亮、安全底座与首启微书** | 1. 集成官方 `read_pico`、`read_pico_pmu`（读取出厂 VCOM）、`epdiy`（含 **`SY7636A` 温度补偿**）、`cst836u` 与 **`esp_littlefs` 抗掉电分区**；<br>2. 实现 `RTC_NOINIT` **坏文件防无限重启安全模式**、单帧合并刷屏、**180° 左手倒握按键镜像**与内置微书《墨简·上手手札》导览蒙版；<br>3. 跑通 macOS SDL2 桌面模拟器。 |
| **M2**<br>*(第 2 周)* | **W3C 中文精排与字体子系统** | 1. 完成中文目录浏览（含空卡自动建目录引导）、`UTF-8 / GB18030` 识别与**无图 TXT 极简线装书封缓存 (`.cov`)**；<br>2. 对齐 W3C `CLReq` 实现**避头尾 + 连续标点挤压 + 盘古微间距 + 底沿 4px 章节微刻度条**，打通 4 档合成加粗、Gamma 黑度与实时预览字体面板；<br>3. 支持**跳转撤回后悔药 (`Jump Back`)** 与一键导出 `/sdcard/读书摘录.md`。 |
| **M3**<br>*(第 3 周)* | **EPUB 自动加载插图、脚注与词典** | 1. 加入 TXT 后台异步正则分章与硬回车断行智能重接，提取 EPUB `<dc:title>` 真实中文书名；<br>2. 集成 `miniz` + `JPEGDEC/PNGdec` 实现 **EPUB 页面插图自动流式缩放、4bpp 抖动、含图页自动切 `GC16` 与轻触横屏看大图灯箱**；<br>3. 集成**页内脚注半屏卡**与**本地离线词典长按查词卡**。 |
| **M4**<br>*(第 4 周)* | **双模传书、低电护池与刷机包** | 1. 集成 `esp_tinyusb` 电脑 U 盘 + **平时断电、按需扫码、5 分钟自关的手机无线传书/传字体管理台**；<br>2. 完成**「定格当前阅读页休眠（深睡禁触控防口袋误触）」**与**「3% 临界低电双备份安全落盘断电」**；<br>3. 打通 `build_firmware.py` 网页一键刷机包 `full.bin` 与 `/sdcard/update.bin` 离线升级。 |

---

> ◀ 上一篇：[04. 本地文件系统与中文排版引擎](./04-local-files-and-cjk-engine.md) ｜ 🏠 [返回总览 README](../README.md)
