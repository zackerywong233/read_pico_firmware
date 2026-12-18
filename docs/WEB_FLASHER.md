# 浏览器刷写与离线升级 / Browser Flashing & Offline Update

小纸 Pico 的 **墨简 (PicoPure)** 在线刷机页（`web/index.html` + `web/installer.js`）基于 WebSerial 与 `esptool-js`，通过 HTTPS 连接 `ESP32-S3` 并写入包含二级引导程序（`DIO + 16MB`）、分区表、主程序与内置资产区（`assets` LittleFS）的合并镜像 `pico-os-merged.bin`：

1. **端口过滤与硬件核验**：默认通过 `0x303A` USB 过滤器屏蔽无关蓝牙与虚拟串口（保留全部串口兼容入口），握手时校验 `ESP32-S3`、Flash 容量与 MAC 并同步 `16 MB` SPI Flash 容量参数；
2. **双安装模式**：支持**全新安装（擦除内置存储）**（`eraseFlash()` 初始化全部分区，首次刷入推荐）与**保留设置升级**（跳过 `0x9000..0xF000` `nvs` 与 `0x820000+` `lfs_state`）；两种模式均不影响 TF 卡内文件与 CW32L010 PMU 出厂 VCOM；
3. **自动退出下载模式重启**：写入校验完成后执行 ESP32-S3 原生 USB-Serial-JTAG 退出下载锁存复位序列，自动启动进入墨简首页。

The **PicoPure (墨简)** browser installer (`web/index.html` + `web/installer.js`) uses WebSerial and `esptool-js` over HTTPS to write `pico-os-merged.bin` to Read Pico (`ESP32-S3`). It filters USB `0x303A` serial ports, verifies `ESP32-S3` / Flash / MAC identity while syncing `16 MB` SPI flash parameters, offers **Clean Install (Full Erase)** vs **Keep Settings Upgrade** (skipping `nvs` and `lfs_state` without touching TF files or PMU VCOM), and runs the ESP32-S3 USB-Serial-JTAG exit-download reset sequence to boot directly into PicoPure.

## 发布流程 / Release Flow

1. 在待发布提交上推送版本标签（例如 `v2.1.1`）。
2. `.github/workflows/release-firmware.yml` 在 `espressif/idf:v6.1` 容器中以 `sdkconfig.defaults` 编译固件，并由 `tools/build_firmware.py` 打包生成 `pico-os-merged.bin`（自动写入并强校验 ESP32-S3 `DIO (0x02)`、`16 MB (0x4F)` 二级引导头与 SHA-256 摘要，并确保包含 `0x620000` `assets` LittleFS 分区），随后导出 `pico-os-<tag>-full.bin` 与离线升级包 `pico-os-app.bin`。
3. 工作流将产物发布至 GitHub Releases，并将 `web/` 与 `pico-os-merged.bin` 同源部署至 GitHub Pages。当仅调整 `web/` 前端时，`.github/workflows/deploy-pages.yml` 会复用最新 Release 的整包镜像独立更新 Pages。

Push a version tag such as `v2.1.1`. `release-firmware.yml` builds with ESP-IDF v6.1 and `sdkconfig.defaults`, runs `tools/build_firmware.py` to produce and verify `pico-os-merged.bin` (enforcing the `DIO + 16MB` ESP32-S3 bootloader header, SHA-256 digest, and non-blank `0x620000` `assets` LittleFS partition), publishes `pico-os-<tag>-full.bin` and `pico-os-app.bin` to GitHub Releases, and deploys `web/` + `pico-os-merged.bin` to GitHub Pages. Frontend-only changes under `web/` trigger `deploy-pages.yml` to redeploy Pages against the latest released firmware image.

## 首次刷入与后续免连线升级 / First Install & Offline Updates

1. **首次刷入墨简 (PicoPure)**：建议先用 `tools/backup_stock_flash.sh` 备份原厂 16 MB Flash 镜像，随后在桌面版 Chrome / Edge 打开在线刷机页，选择**全新安装（擦除内置存储）**完成刷入。
2. **后续离线升级**：将新版 `update.bin` 或 `pico-os-app.bin` 放入 TF 卡根目录（`/sdcard/`），在设备「设置 → 离线升级」点按即可写入备用 OTA 槽位，重启自检通过后才固化新槽，异常自动回滚。

For a first install of PicoPure (墨简), optionally back up stock flash with `tools/backup_stock_flash.sh`, then select **Clean Install** in the browser flasher. For subsequent updates, place `update.bin` or `pico-os-app.bin` at `/sdcard/` and trigger **Offline Update** in Settings with automatic bootloader rollback protection.

## 维护红线 / Maintainer Rules

- `sdkconfig.ci` 仅用于 CI 编译检查；发布固件必须使用 `sdkconfig.defaults`（`DIO` 引导 + 120 MHz Zbit Flash HPM + 120 MHz Octal PSRAM）。
- `web/manifest.json` 中的 `./pico-os-merged.bin`（偏移 `0`）须与 `release-firmware.yml` 及 `deploy-pages.yml` 保持一致。

- `sdkconfig.ci` is compile-only; release builds must use `sdkconfig.defaults`.
- Keep `./pico-os-merged.bin` at offset `0` in `web/manifest.json` aligned with `release-firmware.yml` and `deploy-pages.yml`.
