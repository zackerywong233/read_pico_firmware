# Read Pico Firmware · PicoPure (墨简)

**Languages:** [English](./README.md) | [简体中文](./README.zh-CN.md) | [日本語](./README.ja-JP.md)

[Contributing](CONTRIBUTING.md) · [Support](SUPPORT.md) · [Security](SECURITY.md) · [Code of Conduct](CODE_OF_CONDUCT.md)

[![License](https://img.shields.io/github/license/MindReset/read_pico_firmware?style=for-the-badge&logo=apache&logoColor=white)](LICENSE)
[![Build](https://img.shields.io/github/actions/workflow/status/MindReset/read_pico_firmware/build.yml?branch=main&style=for-the-badge&logo=githubactions&logoColor=white)](https://github.com/MindReset/read_pico_firmware/actions)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1-E7352C?style=for-the-badge&logo=espressif&logoColor=white)
![Target](https://img.shields.io/badge/target-ESP32--S3-E7352C?style=for-the-badge&logo=espressif&logoColor=white)

Read Pico (`RDP-G01-W`) is a 4.7-inch 313 PPI monochrome e-paper development board powered by ESP32-S3, created by Shenzhen MindReset Technology Co., Ltd.

This repository provides **PicoPure (墨简)** — a pure, local-first Chinese e-book reader firmware built from the ground up for effortless pocket reading, classical-grade W3C `CLReq` CJK typesetting, instant cold-boot resume, and weeks-long battery life with 0 mA idle RF.

Agent architecture notes, `board_hal` contracts, glossary, and coding rules live in [AGENTS.md](AGENTS.md). Full five-part engineering design specs live under [docs/](docs/).

## Documentation & Ecosystem

- [Official Read Pico documentation](https://dot.mindreset.tech/docs/read_0)
- [Dot Open Platform](https://github.com/MindReset/dot_open_platform): explore other Dot devices, pin maps, and enclosure files.
- [Onboarding & Developer Guide](docs/ONBOARDING.md) · [Browser Flashing & Offline Update](docs/WEB_FLASHER.md) · [ORD-1 Open Reading Data Spec](docs/READING_DATA_SPEC.md) · [Host Simulator](host_sim/README.md)

## Hardware

| Item | Specification |
| --- | --- |
| MCU | ESP32-S3, 16 MB Flash (Zbit HPM) and 8 MB Octal PSRAM, both at 120 MHz |
| Display | 4.7" monochrome e-paper (`E0470A01`), 1216 × 684 (313 PPI), 16 gray levels, 16-bit parallel LCD interface |
| EPD power | SY7636A with real-time ambient thermistor readout; HV rails shut off immediately after every refresh |
| PMU | CW32L010 over custom I2C (`0x2A`): battery SOC/voltage, charging, RTC, factory VCOM storage, and rail cutoff |
| Touch & Keys | CST836U two-point capacitive touch + three chin capacitive keys (`KEY1` / `KEY2` / `KEY3`) + physical right-edge Power key |
| IO expander | FCA9555 (`INT#` on GPIO41 for light-sleep wake, EPD control lines, and TF card detect) |
| Storage | MicroSD card over 1-bit SDMMC (`/sdcard`) + internal LittleFS (`assets` & power-loss-safe `lfs_state`) |
| Other | SC7A20H accelerometer and GPIO2 buzzer (kept powered down by default for zero standby drain) |

## Highlights of PicoPure (墨简)

| Pillar | Capabilities |
| --- | --- |
| Four-View Pure UX | No launcher bloat or nested scrolling menus — just **Bookshelf (`VIEW_LIBRARY`)**, **Immersive Reader (`VIEW_READER`, 96% screen ratio)**, **Quick Sheet, Live Font Panel & Excerpt/Stats Sheets (`VIEW_READER_MENU` / `VIEW_FONT_SETTINGS` / `VIEW_READING_STATS`)**, and **6-Item Settings & Zero-Power Sleep (`VIEW_SETTINGS` / `VIEW_SLEEP`)**. Holding `KEY2` (500 ms) from any screen returns straight to the Bookshelf. |
| W3C `CLReq` CJK Typesetting | Standard `2em` paragraph indent (stripping messy leading spaces), Kinsoku Shori line-start/end rules with micro-justification, Yakumono Tsume adjacent full-width punctuation squeezing, `0.22em` Pangu CJK-Latin breathing space, atomic `——`/`……` pairs, 4-way (`0°/90°/180°/270°`) rotation with smart key mirroring, and `1216 × 684` two-column landscape spread. |
| 8 Native Streaming Formats | Native streaming support for **EPUB 2/3 & KePub** (`.epub`), **TXT** (`UTF-8` / `GB18030` / `UTF-16` with hard-linebreak unwrapping & regex TOC), **Markdown** (`.md` / `.markdown` with YAML frontmatter), **Mobipocket** (`.mobi` / `.azw` / `.prc`, DRM-free PalmDOC LZ77 + EXTH), **FictionBook** (`.fb2` / `.fb2.zip` with inline notes & Base64 figures), **CBZ Comics** (`.cbz` natural-sorted frames), **HTML** (`.html` / `.htm`), and **RTF** (`.rtf`), complete with `>= 48 × 48 px` footnote popovers, `Jump Back` undo, `4bpp`/`1bpp` dithering, and `1x`/`2x` Lightbox. |
| Smart Excerpts & `ORD-1` Analytics | Smart natural-sentence boundary picker (`◀ Prev` / `Next ▶` / `Expand` / `Whole Paragraph`), `1px` pencil-underline echo on reading pages, and an on-device Excerpt Notebook with 1-tap jump-to-source. Tracks per-book progress, active reading duration, daily streaks, and a **26-week (182-day) 5-level grayscale Reading Heatmap** (also available as a zero-power lockscreen), persisted under `/sdcard/ReadingData/` following the cross-firmware [`ORD-1` Open Reading Data Spec](docs/READING_DATA_SPEC.md) alongside `/sdcard/读书摘录.md`. |
| Pro Font, Offline Dict & Safety | Stream `.ttf` / `.otf` / `.ttc` up to 35 MB from `/sdcard/Fonts` within a 2 MB arena with 4-level advance-preserving synthetic bold and 4-level Gamma/binary contrast; `< 3 ms` `.pdict` / StarDict lookup with English stemming; driverless `TinyUSB MSC`, on-demand dual-QR Wi-Fi portal (`0 mA` idle, 300 s auto-off), `.cov` thread-bound covers, dual-backup sessions, `RTC_NOINIT` Crash Guard, `<= 3%` critical battery cutoff, and `/sdcard/update.bin` offline OTA. |

## Build, Flash & Desktop Simulator

### 1. Guided Browser Flasher & Offline Updates

Open the [Guided Browser Flasher](https://zackerywong233.github.io/read_pico_firmware/) in desktop Chrome or Edge to inspect firmware highlights, filter USB serial ports exclusively to Read Pico (`VID 0x303A`), verify chip/Flash/MAC identity, choose between **Clean Install (Erase internal Flash)** and **Keep Settings Upgrade** (preserving `nvs` Wi-Fi credentials & `lfs_state`), monitor the 5-stage progress bar, and follow the post-flash wake & TF card guide (TF card files and factory VCOM in the CW32L010 PMU remain untouched). Subsequent updates require no browser or cable tools — simply copy `update.bin` to `/sdcard/update.bin` and tap **Offline Update** in Settings. See [Browser Flashing](docs/WEB_FLASHER.md).

### 2. ESP-IDF v6.1 Build

Requires ESP-IDF v6.1 (`components/read_pico/read_pico_flash_hpm.c` uses v6 `esp_flash_chips/spi_flash_override.h`).

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

`sdkconfig.defaults` configures 120 MHz Flash HPM and 120 MHz Octal PSRAM for the onboard Zbit part. CI compile checks use `sdkconfig.ci` (80 MHz default timing); never ship `sdkconfig.ci` as a release build.

### 3. macOS / Linux Host Simulator & Regression Suite

100% of `board_hal` + `picopure_core` compiles and runs natively on macOS and Linux without hardware:

```sh
# Run full C + Python regression suite (189 assertions) & CLI smoke test
bash tools/run_picopure_host_tests.sh

# Or build with CMake (auto-enables interactive SDL2 desktop window if installed)
cmake -B host_sim/build host_sim && cmake --build host_sim/build
./host_sim/build/picopure_sim
```

## Repository Layout

```text
main/
  app_main.c            ESP32-S3 boot: Crash Guard, BSP init, PMU VCOM, OTA verify, pp_app_run_loop
boards/
  read_pico_hal/        Read Pico board_hal: 4-way 4bpp EPD, thermal LUT, Wi-Fi portal, USB MSC, OTA
components/
  board_hal/            Platform-independent HAL & Coalesced Paint contract
  picopure_core/        MIT core: PSRAM arenas, CJK typesetter, fonts, TXT/EPUB, dict, covers, 4-view UI
  read_pico/            Official BSP: I2C, EPD timing, TF card, buzzer, Zbit flash HPM
  read_pico_pmu/        CW32L010 PMU I2C protocol host
  epdiy/                Trimmed parallel-LCD e-paper driver (LGPL-3.0-or-later)
  e0470_epaper_waveform/ Panel waveforms and trimmers
  cst836u/ sc7a20h/ fca9555/ sy7636a/ pwm_audio/   Peripheral chip drivers
host_sim/               macOS/Linux desktop simulator (SDL2 window + headless PGM exporter)
assets/                 Built-in LittleFS assets (subset TTF, GBK LUT, welcome EPUB, portal UI, dict)
tools/                  Asset builders, merged firmware packager, flash backup, and host regression tests
docs/                   Five-part PicoPure engineering specs, Onboarding, Web Flasher, and Changelog
```

## Pinout

| Function | GPIO |
| --- | --- |
| I2C SCL / SDA | 40 / 39 (400 kHz) |
| EPD data D0–D15 | 4–18, 45 |
| EPD XLE / XSTL / XCL / SPV / CKV | 3 / 46 / 21 / 47 / 48 |
| FCA9555 INT# | 41 (light-sleep wake source) |
| CST836U INT# | 43 |
| SC7A20H INT1 | 1 |
| TF card CLK / CMD / D0 | 38 / 42 / 44 |
| Buzzer | 2 |

EPD power enable, `XOE`, `MODE`, `VCOM_EN`, `PGOOD`, touch reset, and SD card detect sit on FCA9555 Port-0. Panel VCOM is factory-calibrated in the CW32L010 PMU and read once at boot; it is never stored in NVS or exposed for user editing.

## Acknowledgments & License

- Board glue & BSP: Apache-2.0 ([LICENSE](LICENSE)); `board_hal` & `picopure_core`: MIT.
- [epdiy](https://github.com/vroland/epdiy): trimmed parallel-LCD fork, LGPL-3.0-or-later ([components/epdiy/LICENSE](components/epdiy/LICENSE)).
- [stb_truetype & stb_image](https://github.com/nothings/stb) (public domain / MIT) and ChaN TinyJPG `tjpgd` ([components/picopure_core/vendor/README.md](components/picopure_core/vendor/README.md)).
- [pwm_audio](https://github.com/espressif/esp-iot-solution/tree/master/components/audio/pwm_audio) and panel waveform tables: Apache-2.0.
- Built-in UI/fallback font `assets/builtin_subset.ttf` is subsetted via `tools/gen_builtin_font.py` from [ChillDuanSans](https://github.com/Warren2060/ChillDuanSans) by Warren2060 (SIL OFL-1.1; full font and license bundled in [sdcard/fonts/](sdcard/README.md)).

Shenzhen MindReset Technology Co., Ltd.
