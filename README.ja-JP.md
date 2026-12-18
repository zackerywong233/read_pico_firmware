# Read Pico ファームウェア · PicoPure (墨簡)

**言語:** [English](./README.md) | [简体中文](./README.zh-CN.md) | [日本語](./README.ja-JP.md)

[貢献ガイド](CONTRIBUTING.md) · [サポート](SUPPORT.md) · [セキュリティ](SECURITY.md) · [行動規範](CODE_OF_CONDUCT.md)

[![License](https://img.shields.io/github/license/MindReset/read_pico_firmware?style=for-the-badge&logo=apache&logoColor=white)](LICENSE)
[![Build](https://img.shields.io/github/actions/workflow/status/MindReset/read_pico_firmware/build.yml?branch=main&style=for-the-badge&logo=githubactions&logoColor=white)](https://github.com/MindReset/read_pico_firmware/actions)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1-E7352C?style=for-the-badge&logo=espressif&logoColor=white)
![Target](https://img.shields.io/badge/target-ESP32--S3-E7352C?style=for-the-badge&logo=espressif&logoColor=white)

Read Pico（型番 `RDP-G01-W`）は、Shenzhen MindReset Technology Co., Ltd. が開発した ESP32-S3 搭載 4.7 インチ（313 PPI）モノクロ電子ペーパー開発ボードです。

本リポジトリは、Read Pico 向けに一から再設計された純粋・ローカルファーストの中国語／CJK 電子書籍リーダーファームウェア **PicoPure（墨簡）** を提供します。ランチャーの肥大化や常時通信を排し、`< 800 ms` の高速レジューム、W3C `CLReq` に準拠した本格的な組版、待機時 `0 mA` の無線完全遮断による数週間のバッテリー持続を実現しています。

AI エージェント向けの構成、`board_hal` 契約、用語集、コメント規約は [AGENTS.md](AGENTS.md) を、全 5 部の設計仕様書は [docs/](docs/) を参照してください。

## 公式ドキュメントとエコシステム

- [Read Pico 公式ドキュメント](https://dot.mindreset.tech/docs/read_0)
- [Dot Open Platform](https://github.com/MindReset/dot_open_platform)：ほかの Dot デバイス資料、ピン配置、ケース設計ファイル。
- [開発者オンボーディング](docs/ONBOARDING.md) · [ブラウザー書き込みとオフライン更新](docs/WEB_FLASHER.md) · [ORD-1 オープン読書データ仕様](docs/READING_DATA_SPEC.md) · [ホストシミュレーター](host_sim/README.md)

## ハードウェア仕様

| 項目 | 仕様 |
| --- | --- |
| MCU | ESP32-S3、16 MB Flash（Zbit HPM）および 8 MB Octal PSRAM（ともに 120 MHz 駆動） |
| ディスプレイ | 4.7 インチ モノクロ電子ペーパー（`E0470A01`）、1216 × 684（313 PPI）、16 階調、16-bit LCD パラレル駆動 |
| 電子ペーパー電源 | SY7636A（リアルタイム温度補正対応。各フレーム更新直後に高圧電源を即座に遮断） |
| 電源管理 | CW32L010（独自 I2C プロトコル `0x2A`：残量／電圧、充放電、RTC、出荷時 VCOM 保持、低電圧遮断） |
| タッチとキー | CST836U 2 点静電タッチ + 下部 3 静電キー（`KEY1` / `KEY2` / `KEY3`）+ 右側面物理電源キー |
| IO エキスパンダー | FCA9555（GPIO41 `INT#` ライトスリープ復帰、パネル制御線、TF カード検出） |
| ストレージ | MicroSD カード（1-bit SDMMC `/sdcard`）+ 内蔵 LittleFS（読み取り専用 `assets` と耐電源断 `lfs_state`） |
| その他 | SC7A20H 加速度センサー、GPIO2 ブザー（待機電力を抑えるため標準でスリープ・無音化） |

## PicoPure（墨簡）の主な特徴

| 分野 | 機能概要 |
| --- | --- |
| 4 画面の純粋な UX | 多層スクロールメニューを排し、**本棚（`VIEW_LIBRARY`）**、**没入型リーダー（`VIEW_READER`、画面占有率 96%）**、**クイックシート・2 タブフォント調整・抜粋／読書統計パネル（`VIEW_READER_MENU` / `VIEW_FONT_SETTINGS` / `VIEW_READING_STATS`）**、**6 項目設定＆ゼロ電力スリープ（`VIEW_SETTINGS` / `VIEW_SLEEP`）** で構成。どの画面からでも `KEY2` 長押し（500 ms）で進捗を保存して本棚へ直行します。 |
| W3C `CLReq` 組版 | 段落先頭の標準 `2em` 字下げ（不要な先頭空白の自動除去）、行頭・行末禁則処理とマイクロ均等割付、連続全角約物の半幅詰め（Yakumono Tsume）、中欧文・数字間の `0.22em` 自動スペース、`——`／`……` の分割禁止、4 方向回転（`0°/90°/180°/270°`）とキー自動反転、`1216 × 684` 横画面 2 段組に対応。 |
| 8 形式ネイティブ対応 | **EPUB 2/3 & KePub**（`.epub`）、**TXT**（`UTF-8` / `GB18030` / `UTF-16` 自動判別・強制改行連結・正規表現目次）、**Markdown**（`.md` / `.markdown`、YAML フロントマター対応）、**Mobipocket**（`.mobi` / `.azw` / `.prc`、DRM フリー PalmDOC LZ77 展開＋EXTH）、**FictionBook**（`.fb2` / `.fb2.zip`、注釈・Base64 画像対応）、**CBZ コミック**（`.cbz` 自然順ページ整列）、**HTML**（`.html` / `.htm`）、**RTF**（`.rtf`）に対応し、`>= 48 × 48 px` ページ内脚注、`Jump Back`、`4bpp`/`1bpp` ディザリング、`1x`/`2x` ライトボックスを備えます。 |
| スマート文抜粋と `ORD-1` 読書記録 | 自然な文境界の自動選択（前の文／次の文／前後拡張／段落全体）、本文上の `1px` 下線エコー、本文へ即座にジャンプできる抜粋ノートを搭載。書籍ごとの進捗・本日および累計読書時間・連続読書日数・**直近 26 週間（182 日）5 階調読書ヒートマップ**（ロック画面にも設定可能）を記録し、他ファームウェアと相互運用可能な [`ORD-1` オープン読書データ仕様](docs/READING_DATA_SPEC.md) に従い `/sdcard/ReadingData/` と `/sdcard/读书摘录.md` に保存します。 |
| フォント・辞書・安全設計 | `/sdcard/Fonts` の最大 35 MB `.ttf` / `.otf` / `.ttc` ストリーミング描画、字幅不変の 4 段階合成ボールド、4 段階コントラスト、`< 3 ms` の `.pdict` / StarDict 辞書（英語ステミング対応）、USB-C マスストレージ（`TinyUSB MSC`）、オンデマンド QR Wi-Fi ポータル（待機 `0 mA`、5 分自動停止）、和綴じ風 `.cov` 表紙、二重バックアップ、`RTC_NOINIT` Crash Guard、`<= 3%` 安全遮断、`/sdcard/update.bin` ローカル OTA に対応。 |

## 書き込み・ビルド・シミュレーター

### 1. ガイド付きブラウザー書き込みとローカル OTA 更新

デスクトップ版 Chrome または Edge で [Read Pico · PicoPure（墨簡）オンライン書き込みページ](https://zackerywong233.github.io/read_pico_firmware/) を開くと、Read Pico 関連ポートのみを表示する USB フィルター（`VID 0x303A`）、`ESP32-S3` チップ／Flash／MAC の検証、**クリーンインストール（内蔵 Flash 消去）** と **設定保持アップデート**（`nvs` と `lfs_state` を保持）の選択、自動リセット起動まで 3 ステップで完了します（TF カード内のデータや CW32L010 PMU 内の出荷時 VCOM は保持されます）。以降の更新は `update.bin`（または `pico-os-app.bin`）を `/sdcard/` 直下に配置し、設定からオフライン更新を実行するだけで完了します。詳細は [ブラウザー書き込みガイド](docs/WEB_FLASHER.md) を参照してください。

### 2. ESP-IDF v6.1 ビルド

ESP-IDF v6.1 が必要です（`components/read_pico/read_pico_flash_hpm.c` が v6 の `esp_flash_chips/spi_flash_override.h` に依存）。

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

`sdkconfig.defaults` は実装された Zbit チップ向けの 120 MHz Flash HPM / Octal PSRAM 設定です。`sdkconfig.ci` は CI のコンパイル確認専用であり、配布用ビルドには使用しないでください。

### 3. macOS / Linux ホストシミュレーターと回帰テスト

`board_hal` と `picopure_core` は実機なしで macOS / Linux 上でそのままビルド・検証できます。

```sh
# C + Python 全自動回帰テスト（189 項目の検証）および CLI スモークテスト
bash tools/run_picopure_host_tests.sh

# CMake によるビルド（SDL2 導入済みの場合は対話型デスクトップウィンドウを自動有効化）
cmake -B host_sim/build host_sim && cmake --build host_sim/build
./host_sim/build/picopure_sim
```

## ディレクトリ構成

```text
main/
  app_main.c            ESP32-S3 起動処理：Crash Guard、BSP 初期化、PMU VCOM、OTA 検証
boards/
  read_pico_hal/        Read Pico 実機 board_hal：4 方向 4bpp 描画、温度補正、Wi-Fi、USB MSC、OTA
components/
  board_hal/            プラットフォーム非依存 HAL ＆ Coalesced Paint 契約
  picopure_core/        MIT コア：PSRAM プール、CLReq 組版、フォント、TXT/EPUB、辞書、表紙、4 画面 UI
  read_pico/            公式 BSP：I2C、EPD タイミング、TF カード、ブザー、Zbit Flash HPM
  read_pico_pmu/        CW32L010 PMU プロトコルホスト
  epdiy/                LCD パラレル経路向け電子ペーパーレンダラー（LGPL-3.0-or-later）
  e0470_epaper_waveform/ パネル波形テーブルとトリミング関数
  cst836u/ sc7a20h/ fca9555/ sy7636a/ pwm_audio/   周辺チップドライバー
host_sim/               macOS/Linux デスクトップシミュレーター（SDL2 ウィンドウ + CLI PGM 出力）
assets/                 内蔵 LittleFS アセット（サブセット TTF、GBK 表、入門 EPUB、Web UI、辞書）
tools/                  アセット生成、結合ファームウェア作成、バックアップ、ホスト回帰テスト
docs/                   PicoPure 設計仕様書（全 5 部）、オンボーディング、書き込み手順、変更履歴
```

## ピン配置

| 機能 | GPIO |
| --- | --- |
| I2C SCL / SDA | 40 / 39（400 kHz） |
| EPD データ D0–D15 | 4–18, 45 |
| EPD XLE / XSTL / XCL / SPV / CKV | 3 / 46 / 21 / 47 / 48 |
| FCA9555 INT# | 41（ライトスリープ復帰ソース） |
| CST836U INT# | 43 |
| SC7A20H INT1 | 1 |
| TF カード CLK / CMD / D0 | 38 / 42 / 44 |
| ブザー | 2 |

パネル電源イネーブル、`XOE`、`MODE`、`VCOM_EN`、`PGOOD`、タッチリセット、カード検出は FCA9555 Port-0 に接続されています。VCOM は工場出荷時に CW32L010 PMU に記録されており、起動時に一度だけ読み取られます（NVS 保存やユーザー編集は行いません）。

## 謝辞とライセンス

- ボード連携層および公式 BSP：Apache-2.0（[LICENSE](LICENSE)）。`board_hal` および `picopure_core`：MIT。
- [epdiy](https://github.com/vroland/epdiy)：LCD パラレル経路向けフォーク、LGPL-3.0-or-later（[components/epdiy/LICENSE](components/epdiy/LICENSE)）。
- [stb_truetype & stb_image](https://github.com/nothings/stb)（パブリックドメイン／MIT）および ChaN TinyJPG `tjpgd`（[components/picopure_core/vendor/README.md](components/picopure_core/vendor/README.md)）。
- [pwm_audio](https://github.com/espressif/esp-iot-solution/tree/master/components/audio/pwm_audio) およびパネル波形テーブル：Apache-2.0。
- 内蔵フォント `assets/builtin_subset.ttf` は Warren2060 氏の [ChillDuanSans](https://github.com/Warren2060/ChillDuanSans)（SIL OFL-1.1）から `tools/gen_builtin_font.py` で生成しています（完全版フォントとライセンスは [sdcard/fonts/](sdcard/README.md) に同梱）。

Shenzhen MindReset Technology Co., Ltd.
