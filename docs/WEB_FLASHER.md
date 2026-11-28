# 浏览器刷写与离线升级 / Browser Flashing & Offline Update

小纸 Pico 的向导式浏览器安装页（`web/index.html` + `web/installer.js`）基于 WebSerial 与 `esptool-js`，通过 HTTPS 连接 ESP32-S3 并写入包含引导程序、分区表、应用与内置资产区（`assets` LittleFS）的合并镜像 `pico-os-merged.bin`。页面内置六项完整向导能力：

1. **固件功能及特色介绍**：直观展示 8 大格式直读、W3C `CLReq` 中文精排、智能选句划线、`ORD-1` 阅读时长与 26 周热力图、离线词典注释及 `0 mA` 射频静默续航；
2. **连接引导与相关设备端口简化**：默认通过 `navigator.serial.requestPort({ filters: [{ usbVendorId: 0x303A, usbProductId: 0x1001 }, { usbVendorId: 0x303A }] })` 屏蔽蓝牙与无关虚拟串口，仅展示小纸 Pico 相关 USB 设备（同时提供兼容模式回退按钮）；
3. **实时硬件识别与防误刷保护**：握手阶段自动读取并展示芯片型号（强制校验 `ESP32-S3`）、Flash 容量、MAC 地址与 USB `VID:PID`；
4. **安装及清除设置方式选择**：支持**全新纯净安装**（调用 `eraseFlash()` 初始化全部分区，首次刷入推荐）与**保留设置升级**（按 `partitions.csv` 自动跳过 `0x9000..0xF000` `nvs` 与 `0x820000+` `lfs_state`，保留已存家庭 Wi-Fi 与内置阅读设置）；两种模式均绝不影响 TF 卡数据与 CW32L010 PMU 出厂 VCOM；
5. **五阶段实时刷机进度条**：动态展示「握手核验 → 拉取固件 → 分区准备 → 压缩写入（含百分比与 KB/s 速率）→ 校验重启」及可展开的底层串口诊断日志；
6. **刷机完成后说明**：刷完自动发送硬件复位信号并展开唤醒步骤、TF 卡目录（`/Books`、`/Fonts`、`/Dicts`、`/ReadingData`）与后续免连线升级说明。

The guided browser installer (`web/index.html` + `web/installer.js`) uses WebSerial and `esptool-js` over HTTPS to write `pico-os-merged.bin` to Read Pico (`ESP32-S3`). It provides a feature showcase, USB `0x303A` port filtering (hiding unrelated serial ports), live `ESP32-S3` / Flash / MAC hardware verification, selectable **Clean Install (Full Erase)** vs **Keep Settings Upgrade** (skipping `nvs` `0x9000..0xF000` and `lfs_state` `0x820000+` while never touching TF files or PMU VCOM), a 5-stage progress bar with transfer rate and diagnostic logs, and a post-flash wake & directory guide.

## 发布流程 / Release Flow

1. 在待发布的提交上创建并推送版本标签（例如 `v2.1.0`）。
2. `.github/workflows/release-firmware.yml` 在 `espressif/idf:v6.1` 容器中以产品配置 `sdkconfig.defaults` 构建固件，生成整包镜像 `pico-os-merged.bin` 与离线升级包 `pico-os-app.bin`（设备同时识别 `/sdcard/update.bin` 与 `/sdcard/pico-os-app.bin`）。
3. 工作流将产物上传至 GitHub Releases，并将 `web/` 与 `pico-os-merged.bin` 同源发布到 GitHub Pages。

刷机页前端有独立修复时，推送 `web/` 变更会触发 `.github/workflows/deploy-pages.yml`：它从最新 GitHub Release 取回已发布的整包固件，只更新 Pages，不重新编译或发布固件；也可在 Actions 页面手动运行该工作流。

Create and push a version tag such as `v2.1.0`. `release-firmware.yml` builds with ESP-IDF v6.1 and product `sdkconfig.defaults`, publishing `pico-os-merged.bin` and `pico-os-app.bin` to GitHub Releases while deploying `web/` alongside `pico-os-merged.bin` to GitHub Pages.

For an independent flasher frontend fix, pushing changes under `web/` triggers `.github/workflows/deploy-pages.yml`. It downloads the already released full firmware image and updates Pages without rebuilding or releasing firmware; the workflow can also be run manually from Actions.

## 首次刷入与后续免刷机升级 / First Install & Offline Updates

1. **首次刷入墨简 PicoPure**：建议先用 `tools/backup_stock_flash.sh` 备份原厂 16 MB Flash 镜像，然后用最新版桌面 Chrome / Edge 打开浏览器刷机页，勾选**擦除设备 Flash**完成初始化（TF 卡书籍与 CW32L010 PMU 内的出厂 VCOM 不受影响）。
2. **后续日常离线升级**：下载 Release 中的 `update.bin` 放入 TF 卡根目录（`/sdcard/update.bin`），在设备「设置 → 版本与本地离线升级」点按确认即可自动流式写入备用 OTA 槽位，重启自检通过后才固化新槽，异常自动回滚。

For the first install of PicoPure, back up stock flash via `tools/backup_stock_flash.sh` if desired, open the Web Flasher in desktop Chrome or Edge, and check **Erase device** so the dual 3 MB OTA + LittleFS layout is initialized (TF card files and PMU VCOM are untouched). Subsequent updates require no browser or cable tools: drop `update.bin` onto `/sdcard/update.bin` and trigger **Offline Update** in Settings, backed by automatic bootloader rollback verification.

## USB 未识别排障 / USB Troubleshooting

小纸 Pico 没有实体 `BOOT` / `RESET` 按键（由 USB Serial/JTAG 自动拉进下载模式）。若串口未出现，请依次尝试：
1. 更换支持数据传输的 USB Type-A 数据线；
2. 让设备睡眠再按电源键唤醒后重试；
3. 重启开发板后重试。

Read Pico has no physical `BOOT` or `RESET` buttons (USB Serial/JTAG enters download mode automatically). If no serial port appears, try a USB-A data cable, cycle sleep/wake, or restart the board.

## 维护红线 / Maintainer Rules

- `sdkconfig.ci` 仅用于编译检查；所有对外发布的浏览器固件与 `update.bin` 必须由 `sdkconfig.defaults`（120 MHz Flash HPM + 120 MHz Octal PSRAM）构建。
- `web/manifest.json` 中的 `./pico-os-merged.bin` 路径必须与 `release-firmware.yml` 拷贝到 `public/` 的产物名称严格一致，且偏移固定为 `0`。

- `sdkconfig.ci` is compile-only; release builds must use `sdkconfig.defaults`.
- Keep `./pico-os-merged.bin` at offset `0` in `web/manifest.json` aligned with `release-firmware.yml`.
