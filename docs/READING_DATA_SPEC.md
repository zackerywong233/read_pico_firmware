# 开放墨水屏轻量阅读数据与摘录规范 (`ORD-1`) / Open E-Ink Reading Data Spec v1.0

本规范定义了保存在 MicroSD / TF 卡 `/ReadingData/` 目录下的**零外部解析库依赖、跨固件互通、人类与脚本可直接阅读**的电子书阅读进度、阅读时长、每日阅读热力图与金句摘录存储格式（简称 **`ORD-1`**）。

This document specifies **`ORD-1`** (Open E-Ink Reading Data v1.0), a zero-dependency, power-loss-safe, human- and MCU-friendly storage format under `/ReadingData/` on a TF/MicroSD card so multiple E-Ink firmwares, desktop scripts, and companion tools can read, share, and display reading progress, reading duration, daily heatmaps, and sentence excerpts without `malloc`-heavy parsers.

---

## 1. 设计目标 / Design Goals

1. **极简嵌入式友好（Zero-Heap MCU Parsing）**：任何 ESP32 / STM32 / RISC-V 固件仅用标准 C 库 `fgets()` + `strchr()` 即可在 `< 2 KB` 栈内存内逐行流式读写，无需引入重型 DOM JSON/SQLite 库。
2. **跨挂载点与跨目录一致识别（Mount-Independent `book_id`）**：不同固件挂载路径可能为 `/sdcard`、`/mnt/sd` 或 `0:/`，用户也可能移动书籍子目录。`ORD-1` 采用内容特征指纹 `book_id`（结合文件字节长度与首尾 2 KB 数据块的 IEEE 802.3 CRC32）作为主键，同时保留相对路径 `rel_path` 与文件大小供路径型固件双向兼容。
3. **原子防掉电（Atomic Persistence）**：状态表更新一律先写入同目录 `.tmp` 临时文件再 `rename()` 原子替换；摘录采用单行追加式 `JSONL`，即使极端断电也不会损坏历史记录。
4. **开箱可读（Human-Readable）**：所有文件均为无 BOM 的 `UTF-8` 纯文本（行尾 `\n`，读取端须兼容 `\r\n`），同时自动同步生成 `/读书摘录.md` 供 Obsidian / Notion 直接导入。

---

## 2. 目录结构 / Directory Layout

以 TF 卡根目录为基准（无 TF 卡时墨简自动镜像至芯片内部 `/lfs_state/ReadingData/`）：

```text
/ReadingData/
  SPEC_V1.txt          # 规范版本标识头与字段速查（供其他固件探测协议版本）
  progress.tsv         # 每本书的阅读进度、阅读状态与累计阅读时长（制表符分隔）
  daily_stats.tsv      # 按自然日聚合的阅读时长、翻页数与摘录数（驱动 26 周阅读热力图）
  excerpts.jsonl       # 句子摘录与批注记录（每行一条独立扁平 JSON 对象）
/读书摘录.md            # 按书名分组的纯 Markdown 人类可读摘录导出副本
```

---

## 3. 跨固件书籍指纹算法 (`book_id`) / Deterministic Book Fingerprint

给定任意电子书文件（字节总长为 `file_size`），按顺序向标准 IEEE 802.3 `CRC-32`（初值 `0xFFFFFFFF`，多项式 `0xEDB88320`，结果按位取反）喂入三段数据：

1. `file_size` 的 4 字节小端无符号整数（`uint32_le`）；
2. 文件起始偏移 `0` 处的最多 `2048` 字节；
3. 若 `file_size > 2048`，再喂入文件末尾 `file_size - 2048` 处的 `2048` 字节。

输出格式化为 8 位小写十六进制字符串（如 `"1a2b3c4d"`）。其他固件匹配书籍时：
- **优先匹配** `book_id` 相同且 `file_size` 相同的记录；
- **回退匹配** `rel_path`（相对 TF 卡根路径，正斜杠分隔，如 `Books/陶庵梦忆.epub`）与 `file_size` 相同的记录。

---

## 4. 文件格式详述 / File Schemas

### 4.1 `/ReadingData/progress.tsv` —— 逐书进度与累计时长表

以 `#` 开头的行为注释行，读取器必须跳过。每条数据行包含 **14 个以单个 `\t` (`0x09`) 分隔的字段**（字段内禁止出现原始 `\t`、`\r`、`\n`，写入前替换为空格）：

```tsv
# ORD-1 progress.tsv
# book_id	format	file_size	progress_pct	status	total_read_sec	read_sessions	spine_idx	block_idx	byte_offset	updated_at	rel_path	title	chapter
1a2b3c4d	EPUB	5908	42	reading	1850	6	1	3	0	2026-11-29T09:30	Books/陶庵梦忆.epub	陶庵梦忆	卷三·西湖七月半
```

| 列序号 | 字段名 | 类型 | 语义说明 |
| --- | --- | --- | --- |
| 0 | `book_id` | 8-hex | §3 计算的内容 CRC32 小写十六进制指纹 |
| 1 | `format` | string | 大写格式名：`TXT` / `EPUB` / `MD` / `MOBI` / `FB2` / `CBZ` / `HTML` / `RTF` |
| 2 | `file_size` | uint32 | 文件精确字节大小 |
| 3 | `progress_pct` | 0..100 | 全书阅读百分比整数 |
| 4 | `status` | enum | `unread` (`0%`)、`reading` (`1..99%`)、`finished` (`100%`) |
| 5 | `total_read_sec` | uint32 | 该书累计有效阅读秒数（仅统计活跃阅读期，休眠与闲置不计） |
| 6 | `read_sessions` | uint32 | 打开阅读会话次数 |
| 7 | `spine_idx` | uint32 | 章节/Spine 索引（纯流式单文件格式为章节序号） |
| 8 | `block_idx` | uint16 | 章节内语义块索引（字节流格式置 `0`） |
| 9 | `byte_offset` | uint32 | 流式格式精确文件字节偏移，或结构化章节块内码点偏移 |
| 10 | `updated_at` | ISO-8601 | 最近阅读本地时间 `YYYY-MM-DDTHH:MM`（无有效 RTC 时填 `0000-00-00T00:00`） |
| 11 | `rel_path` | string | 相对 TF 卡根目录路径（不含前导 `/`） |
| 12 | `title` | string | 解析出的展示书名 |
| 13 | `chapter` | string | 当前所在章节标题 |

### 4.2 `/ReadingData/daily_stats.tsv` —— 每日阅读统计与热力图数据源

按日期升序排列，每个活跃自然日占一行，包含 **5 个 `\t` 分隔字段**：

```tsv
# ORD-1 daily_stats.tsv
# date	read_sec	pages_turned	excerpts_added	books_touched
2026-11-28	2460	48	3	2
2026-11-29	920	19	1	1
```

| 列序号 | 字段名 | 类型 | 语义说明 |
| --- | --- | --- | --- |
| 0 | `date` | `YYYY-MM-DD` | 本地自然日（RTC 未同步时使用单调回退日期 `2026-01-01` 起计） |
| 1 | `read_sec` | uint32 | 当日累计有效阅读秒数 |
| 2 | `pages_turned` | uint32 | 当日翻页总次数 |
| 3 | `excerpts_added` | uint32 | 当日新增句子/生词摘录条数 |
| 4 | `books_touched` | uint32 | 当日阅读过的不同书籍数量 |

**推荐墨水屏 5 阶阅读热力图分档（与墨简内置一致）**：
- Level 0（无填充底框）：`read_sec == 0`
- Level 1（浅灰 `0xB`）：`1 .. 599` 秒（`< 10` 分钟）
- Level 2（中灰 `0x8`）：`600 .. 1799` 秒（`10 .. 29` 分钟）
- Level 3（深灰 `0x5`）：`1800 .. 3599` 秒（`30 .. 59` 分钟）
- Level 4（纯黑 `0x0`）：`>= 3600` 秒（`>= 60` 分钟）

### 4.3 `/ReadingData/excerpts.jsonl` —— 跨固件金句摘录流

每行是一个**不换行的扁平 UTF-8 JSON 对象**，固定键名如下：

```json
{"v":1,"id":"9f04b12c","book_id":"1a2b3c4d","title":"陶庵梦忆","chapter":"卷三·西湖七月半","pct":42,"spine":1,"block":3,"offset":128,"len":14,"created_at":"2026-11-29T09:32","text":"莫说相公痴，更有痴似相公者。","note":""}
```

- `id`：摘录内容与锚点生成的 8 位十六进制去重 ID。
- `spine` / `block` / `offset` / `len`：原文精确位置与码点/字节跨度，使阅读器在翻到该页时可直接在对应字形下方绘制 **1px 下划线回显**，并支持在「摘录簿」中一键跳回原文。
- `text`：UTF-8 原文句子（内部 `"`、`\`、`\n` 按标准 JSON 转义为 `\"`、`\\`、`\n`）。
- `note`：可选简短批注或词典释义标签（无批注时为空串 `""`）。

---

## 5. 其他固件最小接入指南 / Minimal Integration Guide for Other Firmwares

1. **只读展示**：挂载 TF 卡后检查 `/ReadingData/daily_stats.tsv` 与 `/ReadingData/progress.tsv` 是否存在，按 `\n` 读取非 `#` 行并用 `strtok_r(line, "\t", &save)` 切分即可直接渲染阅读时长、热力图、在读列表；逐行扫描 `/ReadingData/excerpts.jsonl` 提取 `"text":"..."` 即可在锁屏或看板轮播用户金句。
2. **协同写入**：更新 `progress.tsv` 或 `daily_stats.tsv` 时请保留未知 `book_id` / 历史日期行，写完 `.tmp` 后 `rename` 覆盖原文件；新增摘录直接以 `"ab"` 追加一行至 `excerpts.jsonl` 即可。
