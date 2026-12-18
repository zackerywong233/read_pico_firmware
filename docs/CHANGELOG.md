# 版本变更 / Changelog

## v2.2.6 · 墨简 (PicoPure) · 2026-12-18

- **修复阅读页左下角当前章节名概率不更新**：重构 `pp_book_current_chapter_index()` 章节定位逻辑，TXT / Markdown 结合当前页起止可见字形偏移，当页中出现新章节或页首落在前导空行时立即更新当前章节且绝不提前跳变，同时保持同页多短章「上一章 / 下一章」单调不前跳；为 EPUB 新增按需 `#fragment` 锚点解析，支持同一 XHTML 内多章节/多节的翻页同步与目录直跳。
  **Fixed intermittent stale chapter title in reader footer**: refine `pp_book_current_chapter_index()` to track active-page visible glyph offsets for TXT/Markdown (updating immediately on mid-page headings and leading blank lines without premature flips, while keeping prev/next chapter strictly monotonic across short chapters), and add on-demand EPUB `#fragment` anchor resolution so multi-chapter single-XHTML spines update the footer accurately on page turns and TOC jumps.
- **千章级目录扩容与 EPUB 目录解析加固**：将目录表改为按需倍增分配（普通书初始 64 条节省约 46 KB PSRAM）并把上限由 512 提升至 2,048（匹配 `EPUB_MAX_SPINE`），升级 TXT/MD `.idx` 索引魔数自动重建旧缓存并兼容尾空格/全角数字/文件尾无换行标题；将 OPF/NCX/`nav.xhtml` 的 `href`/`src` 缓冲扩至 512 字节以防 URL 编码长中文文件名截断漏章，补齐 XML 注释跳过、原始 `%XX` 路径兜底、`<spine toc="...">` 兜底及 EPUB 3 单条占位 `toc.ncx` 自动回退 `nav.xhtml`。宿主回归测试扩充至 1,095 项断言。
  **2,048-chapter dynamic TOC & EPUB TOC parser hardening**: grow the TOC table on demand (64-entry initial allocation saving ~46 KB PSRAM on typical books) up to 2,048 chapters matching `EPUB_MAX_SPINE`, bump TXT/MD `.idx` cache magic to auto-rebuild truncated caches, widen OPF/NCX/`nav.xhtml` `href`/`src` buffers to 512 B for long URL-encoded CJK paths, skip XML comments, add literal `%XX` and `<spine toc="...">` fallbacks, and auto-adopt `nav.xhtml` when an EPUB 3 `toc.ncx` is a 1-entry stub (1,095 host assertions).

## v2.2.5 · 墨简 (PicoPure) · 2026-12-15

- **大部头多章 EPUB 看门狗重启修复与挂载提速**：重构 `toc.ncx` 解析器，改为循环外单次探测 `ncx:` 命名空间并将 `<content>` 查找限定在 `[np, next_np)` 区间，彻底消除 400KB+ 多千章 NCX 每条目 3 次全文 `strstr` 扫描引发的 10 秒 TWDT 复位进安全模式问题；将 `<dc:creator>` 与 `<meta name="cover">` 扫描限定在 `</metadata>` 内，挂载阶段优先复用空闲 512 KB `chapter_text_pool` 承接大 OPF/NCX，并在 ZIP CD 解析期规范化 Windows 反斜杠 `\` 与前导 `./` 路径；新增限频协作让步 `hal_yield()`（真机每 20ms 最多让出 1 tick）覆盖 ZIP/OPF/NCX/NAV/DEFLATE 与流式图片解码长循环，并修复真机 `tinfl_decompress` 残余字节未 `memmove` 补读及零进展循环隐患。
  **Large multi-chapter EPUB TWDT fix & mount speedup**: refactor `toc.ncx` parsing to detect the `ncx:` namespace once up-front and bound `<content>` lookup to `[np, next_np)`, eliminating the 3× full-file `strstr()` scan per `<navPoint>` that triggered 10s TWDT safe-mode reboots on 400KB+ multi-thousand-chapter EPUBs; bound OPF metadata queries to `</metadata>`, reuse the idle 512 KB `chapter_text_pool` during mount for large OPF/NCX files, normalize Windows `\` and leading `./` ZIP entry names, add rate-limited `hal_yield()` across long parse/inflate/image loops, and fix ESP32-S3 `tinfl_decompress` leftover-byte `memmove` refill and zero-progress termination guards.
- **DEFLATED 大封面与插图零整图缓冲流式解码**：新增 `pp_image_decode_deflate_slice_4bpp()`，在 ESP32-S3 上通过 ROM `tinfl_decompress` 32 KB 环形窗 + 4 KB 读缓冲（共 ~47 KB PSRAM）边解压边驱动 `tjpgd` / PNG / BMP 流式解码器，将 EPUB/CBZ 中 `method=8` 压缩且 `>384 KB`（如 1.7 MB+ 封面 JPEG/PNG）直接流式解入 4bpp 静态池，彻底消除 8 MB PSRAM 真机首页封面与锁屏书封 OOM 空白。宿主回归测试扩充至 1,060 项断言。
  **Zero-full-buffer streaming decode for large DEFLATED EPUB covers & images**: add `pp_image_decode_deflate_slice_4bpp()` using a ~47 KB ROM `tinfl_decompress` 32 KB ring + 4 KB chunk reader feeding `tjpgd`/PNG/BMP streaming decoders on ESP32-S3, routing `method=8` EPUB/CBZ images `>384 KB` directly to streaming decode so 1.7 MB+ DEFLATED covers render reliably on 8 MB PSRAM hardware (1,060 host assertions).

## v2.2.4 · 墨简 (PicoPure) · 2026-12-15

- **大字体流式加载与安全模式配置保护**：新增 OpenType CFF（`.otf` 与 CFF `.ttc`，含非 CID 与多 FD CID-keyed `FDArray`/`FDSelect`/全局与局部子程序）流式字体渲染引擎；优化大字数 TrueType（45,000–65,535 字形 `.ttf`/`.ttc`）流式装载，固定 256 槽 `synth_loca`（1 KB）、按需文件流式读取 `orig_loca`、仅保留单张最优 Unicode `cmap` 子表、按 `num_hmetrics * 4` 裁剪 `hmtx` 并动态紧缩分配主字体与 `fallback.ttf/.otf` 空间。修复安全模式休眠将临时清空的 `font_file` 覆写回 SD `config.json` 的问题，并在手动打开书籍或主动打开字体面板时恢复 `/Fonts` 扫描。
  **Large font streaming & Safe Mode config preservation**: add a streamed OpenType CFF engine (`.otf` & CFF `.ttc`, supporting non-CID and multi-FD CID-keyed `FDArray`/`FDSelect`/Global & Local Subrs); optimize large-glyph-count TrueType (45k–65k glyphs) streaming with a fixed 1 KB `synth_loca`, on-demand file-streamed `orig_loca`, single best Unicode `cmap` subtable extraction, trimmed `hmtx`, and dynamic primary/`fallback.ttf|.otf` packing. Prevent Safe Mode sleep from overwriting SD `config.json` `font_file`, and restore `/Fonts` scanning when the user opens a book cleanly or opens Font Settings.
- **大体积 EPUB 防栈溢出、防看门狗与低内存加固**：启用 `STBI_NO_GIF` 将 `stbi__load_main()` 栈帧由 35.8 KB 降至 1.9 KB（消除含 PNG/BMP/渐进式 JPEG EPUB 的 32 KB `app_main` 栈溢出重启）；将流式 PNG/BMP 解码器扩展至统一文件切片与内存缓冲并把大图 JPEG 路由至 28 KB 条带流式解码；ZIP Central Directory 改为 16 KB 两遍流式解析、ESP32-S3 DEFLATE 改为 8 KB 分块流式直驱 ROM `tinfl_decompress`、STORED 图片直接从文件切片流式解码；引入 ZIP 条目与 OPF `id` $O(1)$ 哈希表并将 `opf_item_t` 压缩至 12 B 以消除 10 秒 TWDT 复位；限制 `hal_psram_alloc()` 仅对 `<=4 KB` 小对象回退片上 SRAM，杜绝大块分配耗尽内部 DMA/FATFS 内存。宿主回归测试扩充至 1,054 项断言。
  **Large EPUB crash, WDT, and low-RAM hardening**: define `STBI_NO_GIF` to shrink `stbi__load_main()` stack frame from 35.8 KB to 1.9 KB (eliminating 32 KB `app_main` stack overflows on EPUB PNG/BMP/progressive JPEG images); unify streaming PNG/BMP decoders across file slices and memory buffers and route large baseline JPEGs to 28 KB banded streaming; stream ZIP Central Directory in 16 KB passes and ESP32-S3 DEFLATE in 8 KB ROM `tinfl_decompress` chunks; stream STORED images directly from file slices; add $O(1)$ hash tables for ZIP entries and OPF manifest IDs with 12-byte `opf_item_t` to eliminate 10s TWDT panics; and cap `hal_psram_alloc()` internal SRAM fallback at 4 KB. Host regression suite expanded to 1,054 assertions.

## v2.2.3 · 墨简 (PicoPure) · 2026-12-12

- **休眠唤醒、触控与外设守护修复**：在进出浅睡前后彻底排空 CW32L010 事件队列并清零 `FCA9555` `IOE_INT`，消除 `CW_INT` 低电平锁存导致的永久唤醒死锁；USB 供电时跳过 4 秒等待与 `SOFT_SLEEP` 断电指令以防主控与 PMU 失步；放宽唤醒后电源键抬键保护窗消除长按开机回弹误重锁；恢复 TinyUSB MSC 拔线/主机弹出自动回书架；修复电容三键固定坐标在连续快按时被去重门限误吞的问题；冷启动开屏动画首帧对齐 32px 物理列执行局部 `MODE_GC16` 洗白，清除断电残影。
  **Sleep/wake, touch, and peripheral guard fixes**: drain CW32L010 pending events around `FCA9555` `IOE_INT` clears so `CW_INT` never latches low during Light Sleep; bypass `SOFT_SLEEP` cutoff while USB-powered to prevent host/PMU desync; extend post-wake Power-key bounce filtering; restore TinyUSB MSC cable-unplug auto-exit; allow rapid consecutive taps on fixed-coordinate capacitive chin keys outside EPD HV windows; and run a 32px-aligned local `MODE_GC16` wash on cold-boot splash Frame 1.
- **无线传书管理台、局域网 OTA 与网页刷机加固**：无线传书期间卸载并硬锁外置字库/词典 SD 句柄，退出时自动重扫重载；SoftAP 热点页明文展示 10 位随机连接密码；修复首次打开管理台未带 PIN 的探测请求误扣失败次数（3 次即锁）的问题；局域网无线 OTA 写入 Flash 期间暂停并发 EPD DMA 刷屏并改由主循环延迟安全重启；修复 UTF-8 长文件名转义边界、重命名同名覆盖拦截、壁纸子目录预览、渐进式 JPEG 壁纸前端转码与网页剪藏 UTF-8 字节截断/防重名/Host 校验；保留设置刷机保留应用镜像内部 `0xFF` 对齐空白段并同步全链路版本号与清单摘要。
  **Wi-Fi portal, LAN OTA, and WebSerial flasher hardening**: unload and lock external font/dictionary SD handles during Wi-Fi transfer; display the 10-character SoftAP password on screen; count PIN failures only when a non-empty PIN is submitted; eliminate concurrent EPD DMA refreshes during `esp_ota_write()` flash erases with deferred main-task reboot; harden UTF-8 JSON escaping, 409 rename checks, wallpaper subfolder preview, progressive-JPEG canvas transcoding, and web-clip byte slicing/CSRF guards; and preserve interior `0xFF` app gaps in `keep_settings` WebSerial upgrades.
- **多格式解析、存储恢复与四视图三键交互优化**：持久化自定义三组版式预设（支持长按预设胶囊存入当前外置字体与间距），补齐 `excerpts.jsonl` / `favorites.txt` / `.cov` 的 `.tmp` 掉电恢复；修复 HTML/EPUB 裸 `<` 截断、`>384KB` FB2 与 `notes` 体跳过、EPUB 命名空间目录与空章节翻页、GB18030 超长段对齐、TXT ~26KB 滑窗重载伪缩进及 RTF `\ucN` 头部预扫；修复跨书摘录跳转覆盖原书撤回点、灰阶插图/CBZ 弹层关闭退化二值 `DU`、阅读计时串入菜单停留、子目录删除卡死、锁屏字体哈希与封面电量衬底；新增查词/摘录浮层一键「搜本章」中文检索桥接、四向按键完整镜像及设置/字体/搜索/摘录簿纯三键闭环导航。宿主回归测试扩充至 1,012 项断言。
  **Multi-format parsers, storage recovery, and 4-view UX polish**: persist customizable 3-slot style presets (long-press any preset pill to save active font and spacing) and `.tmp` recovery for excerpts/favorites/covers; fix bare `<` truncation, `>384KB` FB2 & `notes` body skipping, namespaced EPUB TOC & empty-spine paging, GB18030 long-paragraph alignment, TXT ~26KB mid-paragraph window reload indents, and RTF `\ucN` header pre-scan; preserve target-book undo position on cross-book excerpt jumps, restore grayscale/CBZ pages via `FULL_GC16` on overlay dismiss, isolate active reading-time accounting, auto-recover deleted bookshelf subfolders, and add a `[搜本章]` CJK chapter-search bridge plus full 4-way 3-key closed-loop navigation (1,012 host assertions).

## v2.2.2 · 墨简 (PicoPure) · 2026-12-06

- **修复真机触控中断串扰与幽灵点击**：将触控、IO 扩展器与控制唤醒改为独立通知位，避免 PMU/SY_PGOOD 中断误触发触控读取；快速抬手补录只接受真实触控中断，并消费已处理坐标，防止刷屏耦合毛刺重放上一次点击。
  **Fixed hardware touch IRQ crosstalk and ghost taps**: use separate task-notification bits for touch, IO expander, and control wakeups so PMU/SY_PGOOD interrupts cannot trigger touch reads; accept fast-lift recovery only on genuine touch IRQs and consume handled coordinates to prevent display-refresh glitches from replaying the previous tap.

## v2.2.1 · 墨简 (PicoPure) · 2026-12-06

- **修复睡眠壁纸 JPEG 解码花屏与亮度溢出噪点**：同步流式 JPEG 壁纸解码器（`tjpgd_stream_out_func`）按 `JD_FORMAT=2` 单字节原生 Y 灰度步长读取，并在 TJpgDec 灰度直出分支补充 `BYTECLIP` 饱和限幅及 `JD_SZBUF=1024` 缓冲，同时升级锁屏缓存版本至 `v3` 自动刷新旧缓存；完整保留 v2.2.0 冷启动与 Y 灰度解码提速。
  **Fixed garbled JPEG lockscreen wallpapers and luminance wraparound speckles**: align the streaming JPEG wallpaper decoder (`tjpgd_stream_out_func`) with `JD_FORMAT=2` 1-byte/pixel native Y output, add `BYTECLIP` saturation in TJpgDec's grayscale output paths, restore `JD_SZBUF=1024`, and bump `lock_cache.raw` to `v3` so stale v2.2.0 caches regenerate automatically while preserving all v2.2.0 boot and Y-only decode speedups.
- **修复浏览器刷机下载**：下载服务器通过 gzip/br 等方式压缩固件响应时，浏览器会先解压再交给刷机页；下载进度不再把压缩传输长度误当成解压后的镜像长度，避免完整镜像因长度不一致被误判为下载不完整。
  **Fixed browser flashing downloads**: when the server compresses firmware responses with gzip/br, browsers decode the body before the flasher receives it; download progress no longer mistakes encoded transfer length for decoded image size and rejects a complete image.
- **固件稳定性与资源边界加固**：修复存储恢复、异常输入解析、字体/图片解码、词典检索、无线凭据与板级 I/O 的边界问题；加强 SD 卡异常、睡眠恢复、OTA 与掉电写入路径的恢复能力，并补充对应回归覆盖。
  **Firmware reliability and resource-bound hardening**: fix edge cases in storage recovery, malformed-input parsing, font/image decoding, dictionary lookup, Wi-Fi credentials, and board I/O; strengthen recovery across SD faults, sleep/resume, OTA, and interrupted writes with regression coverage.
- **启动与运行效率**：减少冷启动期间的同步工作，优化字库、词典、图片和文本的按需加载与流式处理；启用更完整的崩溃诊断配置。
  **Boot and runtime efficiency**: reduce synchronous work during cold boot and improve lazy loading and streaming for fonts, dictionaries, images, and books; enable fuller crash diagnostics.
- **浏览器刷机发布链路**：合并镜像校验分区边界、ESP 镜像校验和与 ESP32-S3 产品头；发布时为刷机清单写入固件 SHA-256 和大小，部署前再次校验 Release 镜像。
  **Browser flasher release pipeline**: validate merged-image partition boundaries, ESP image checksums, and the ESP32-S3 product header; publish firmware SHA-256 and size in the flasher manifest and verify the Release image before deployment.

## v2.1.12 · 墨简 (PicoPure) · 2026-12-04

- **修复与加固**：修复冷启动与睡眠唤醒、按键/USB 拔线事件、无线传书与 OTA 清理、外置书籍格式解析、EPUB/插图内存边界及阅读状态恢复中的审查问题；刷机页加强芯片与 Flash 容量核验、异常连接清理，并在保留设置升级时完整保留镜像内部空白区，避免旧固件数据残留。宿主回归测试通过 902 项断言。
  **Fixes and hardening**: address audit findings in cold boot and sleep wake, key/USB unplug events, Wi-Fi transfer and OTA cleanup, book format parsing, EPUB/image memory bounds, and reading-state recovery; strengthen flasher chip/flash-capacity checks and connection cleanup, and preserve interior image gaps during settings-preserving upgrades. Host regression suite passes 902 assertions.

## v2.1.11 · 墨简 (PicoPure) · 2026-12-01

- **修复**：修复彻底关机或深睡断电后冷开机时，开屏「墨简」Logo 动画因首帧仅走差分 `MODE_DU` 跳过白底而与屏幕残留内容重叠不清的问题；首帧改为对整张居中卡片（`384×256`，与面板 32px 物理列对齐、四周 16px 白边）执行局部全像素 `MODE_GC16` 洗白并同步浮现方印，后续两帧继续走 8 帧短跟随 `DU` 叠出横线、副标与外框，且不消耗后续正文/书架首屏的完整清屏基准，宿主回归测试扩充至 858 项断言。
  **Fixed**: fix cold-boot "墨简" splash logo overlapping prior screen content after full power-off or deep-sleep cutoff caused by differential `MODE_DU` skipping white background pixels; Frame 1 now runs a full-pixel local `MODE_GC16` wash over the 32px-aligned centered card (`384×256`, 16px white margin) alongside the seal while Frames 2 and 3 draw strictly inside the washed card via 8-frame follow `DU` without consuming the cold-boot full-clear baseline, backed by 858 host test assertions.

## v2.1.10 · 墨简 (PicoPure) · 2026-12-01

- **新增**：新增流式低内存锁屏壁纸解码器，直接从磁盘流式解码 JPG / PNG / BMP（支持 >1.5 MB 大图、渐进式 JPEG 浏览器端自动转码、1 级子目录及损坏图自动跳过）；本章搜索新增多页触控翻页，壁纸/真实书封锁屏右上角电量改用白底黑框胶囊防深色图遮挡。
  **Added**: add low-RAM streaming JPEG/PNG/BMP lockscreen wallpaper decoders (supporting >1.5 MB files, browser-side progressive JPEG transcoding, 1-level subfolders, and automatic skip on corrupt images); add touch pagination for multi-page chapter search and a white-pill battery badge for dark wallpaper/cover lockscreens.
- **修复**：修复严重低电 (`<3300 mV`) 时电量误报 `100%` 击穿低电保护、浅睡按住 0.6–1.4 秒唤醒后二次锁屏、USB 供电回退浅睡卡在 `SOFT_SLEEP`、关机未先停无线传书/U 盘、高压耦合触控幽灵点击及无线传书前端内联 `onclick` DOM XSS；修复 RTF 翻页跨 16 KB 滑窗乱码、HTML `<script>` 内含 `<` 导致整章空白、横屏双栏全幅插图文字叠画、标点挤压折行右偏、Markdown `***粗斜体***` 误吞、原子落盘 `.tmp` 恢复、超 400 天统计截断、JSON 键名串台与内置书摘录回跳路径错误。
  **Fixed**: fix `<3300 mV` low-battery jumping to `100%`, re-sleep after 0.6–1.4s wake holds, USB-powered `SOFT_SLEEP` fallback, missing Wi-Fi/MSC teardown on power-off, HV-coupled ghost taps, and portal inline `onclick` DOM XSS; fix RTF `\uc2` sliding-window corruption, `<script>` `<` blank chapters, 2-column full-bleed text overlap, punctuation squeeze line-end overhang, Markdown `***` false HR, atomic `.tmp` recovery, >400-day stats truncation, lexical JSON parsing, and built-in guide excerpt jump paths.
- **优化**：同步网页对时修改的时区至持久化配置；补全 USB U 盘拔线自动退出、无线传书壁纸子目录预览与大文件上传前覆盖/配对码预检、省略号书名支持；优化设置页防误触电量退出、重置超时自动撤防、阅读菜单边界提示、阅读时长防回退与词典浮层方向键边界体验，宿主回归测试扩充至 854 项断言。
  **Improved**: persist browser-synced timezones to config; add USB MSC unplug auto-exit, wallpaper subfolder browsing/preview, pre-upload conflict/PIN checks, and ellipsis filename support; refine Settings top-bar tap bounds, auto-disarming reset confirmation, Reader Menu boundary toasts, reading-time sync, and orientation-aware dictionary key bounds, backed by 854 host test assertions.

## v2.1.9 · 墨简 (PicoPure) · 2026-12-01

- **新增**：无线传书管理台新增锁屏壁纸页签，支持手机相册上传、预览，并在浏览器端压缩超大图片及转换 WebP/HEIC 为 JPG；设备端校验图片格式和 1.5 MB 上限，壁纸增删后更新锁屏轮播计数。
  **Added**: add a lockscreen wallpaper tab to the Wi-Fi portal with mobile photo upload and preview, client-side resizing and WebP/HEIC conversion to JPEG, device-side format and 1.5 MB checks, and refreshed carousel counts after edits.
- **修复**：完善 OTA 启动确认与失败回滚，修复局部刷新可能缺字/空白、长按查词后浮层误关闭、FAST 扫描欠载恢复、SD 卡卸载同步及无线请求清理等问题。
  **Fixed**: confirm OTA only after successful startup and roll back failures; fix missing text during partial refresh, dictionary popover dismissal after long-press, FAST scan underrun recovery, SD unmount synchronization, and portal request cleanup.
- **优化**：改善触控异常时电源键可用性、PMU 时钟刷新与触控响应；加强受保护目录、多字节文件名和低电量 OTA 防护，并启用 Flash coredump 诊断。
  **Improved**: preserve Power-key availability during touch faults, improve PMU clock refresh and touch response, strengthen protected-directory, UTF-8 filename and low-battery OTA safeguards, and enable Flash coredump diagnostics.

## v2.1.8 · 墨简 (PicoPure) · 2026-11-30

- **固件稳定性与无线/存储安全修复**：修复 OTA 启动确认时机，硬件绑定或应用初始化失败时正确回滚；改善按键与触控异常时的电源键可用性、PMU 时钟刷新、刷屏欠载恢复及 SD 卡卸载同步；缩短 SY7636A I2C 锁占用，避免电源轨等待期间阻塞触控；加固无线管理台停止/请求清理、受保护目录写入与多字节文件名处理，并将低电量 OTA 拦截扩展至 0% 电量；启用预留 Flash coredump 诊断。同步补充格式解析、字库、存储与状态机回归覆盖，宿主测试通过 702 项断言。
  **Firmware reliability and Wi-Fi/storage safety fixes**: confirm OTA images only after hardware binding and app initialization succeed, rolling back failures; improve physical Power-key availability during touch faults, PMU clock refresh, EPD underrun recovery, and SD unmount synchronization; shorten SY7636A I2C lock holds so rail delays do not block touch; harden portal shutdown/request cleanup, protected-directory writes, and UTF-8 filenames; extend the unplugged low-battery OTA gate to 0% SOC; and enable the reserved Flash coredump for diagnostics. Expand parser, font, storage, and state-machine regression coverage; host tests pass 702 assertions.

## v2.1.7 · 墨简 (PicoPure) · 2026-11-30

- **阅读菜单长字体名排版、设置局部灰阶刷新、长按查词防误关与白底唤醒提示修复**：
  1. **阅读展开页与字体页长字体名防截断**：新增 `fit_utf8_with_ellipsis()` 按像素预算仅对超长第三方字体名做省略号截断，确保阅读展开页 Row 3 按钮右侧「`(+字重) · 版式 ▶`」与字体精调页「`(%d/%d) ▶`」始终完整可见；
  2. **设置页局部刷新防欠驱缺字/空白**：将设置页与字体面板局部刷新改为无闪 16 灰阶 `EPD_REFRESH_PARTIAL_GC16`（`MODE_GL16` 全像素区域驱动 + `SCAN_FULL`），点按跳转焦点时同步清理旧焦点行，根治连续切换「休眠锁屏画面」7 档时因 `0xE` 纸感底色叠加 `MODE_DU` 欠驱导致的缺字与空白；同步修复 `board_read_pico.c` 中 `FAST` 扫描欠载回退仍走差分 `MODE_DU` 被跳过的问题（改用 `epd_hl_update_area_full(..., MODE_GC16, ...)` 强制恢复）；
  3. **长按查词防抬指回弹自动关闭**：在 `board_read_pico.c` 中保护队列内 `INPUT_EVT_TOUCH_LONG` 不被普通轻触覆盖，长按触发后要求连续 4 帧（约 32 ms）稳定抬指才结单并启用 350 ms `s_touch_lockout_ms` 屏蔽抬指回弹与 `event==1` 补录；在 `pp_app.c` 词典弹出后叠加 450 ms 背景防误关保护窗（手动点 `[×]` 与词典内按钮仍即时响应）；
  4. **白底黑字唤醒提示**：将休眠按键唤醒右下角「正在唤醒 · 加载中…」提示改为白底黑框黑字，并在深睡冷启唤醒（`!s_panel_cleared_since_boot`）时对该局部区域走全像素 `MODE_GC16` 擦白，避免与黑底白字休眠提示重叠难以辨认，宿主回归测试扩充至 597 项断言。
  **Reader menu long-font fit, Settings partial GL16 refresh, dictionary bounce guard & black-on-white wake badge**:
  1. **Preserve trailing layout label with long third-party fonts**: add `fit_utf8_with_ellipsis()` so overly long font display names ellipsize within remaining pixel budget without clipping `(+weight) · 版式 ▶` in Reader Menu Row 3 or `(%d/%d) ▶` in Font Settings;
  2. **Fix missing/blank text on Settings partial updates**: switch Settings and Font Settings partial commits to non-flashing `EPD_REFRESH_PARTIAL_GC16` (`MODE_GL16` full-area update on `SCAN_FULL`) and repaint previous focus rows on tap jumps to eliminate `0xE` paper-tint DU under-drive blanking while cycling Sleep Screen styles; also fix `FAST`-scan underrun recovery in `board_read_pico.c` to run `epd_hl_update_area_full(..., MODE_GC16, ...)` instead of a zero-diff no-op `MODE_DU`;
  3. **Prevent dictionary popover auto-close after long-press**: protect `INPUT_EVT_TOUCH_LONG` in the input queue, require 4 clean untouched frames (~32 ms) after long-press before release, apply a 350 ms `s_touch_lockout_ms` bounce/lift-IRQ lockout in `board_read_pico.c`, and enforce a 450 ms post-paint backdrop dismiss guard in `pp_app.c` (while keeping explicit `[×]` and in-card actions instant);
  4. **Black-on-white wake hint badge**: restyle the bottom-right waking badge to black text on a white box with a 2 px black border and use partial full-area `MODE_GC16` on cold wake (`!s_panel_cleared_since_boot`) so it cleanly erases any underlying dark sleep badge, backed by 597 host test assertions.

## v2.1.6 · 墨简 (PicoPure) · 2026-11-30

- **离线词典导入兼容性、大词库稀疏索引与查词诊断修复**：支持递归扫描 `/sdcard/Dicts` 多级子目录内的 `.pdict` 与 StarDict 词典包；原生支持 dictzip 压缩的 `.dict.dz`（O(1) 分块随机解压）与 `.idx.gz` 首次自动流式解压；将 StarDict 索引改为最多 4096 锚点的稀疏块索引（单本上限仅 16 KB PSRAM，词条上限提升至 200 万且支持自动识别 `stardict_strcmp`/`strcmp` 排序），并取消空闲态常驻 FATFS 句柄以消除 `max_files=16` 压力与 USB U 盘挂载前句柄残留；修复 `.ifo` 中 `synwordcount=` 遮蔽 `wordcount=`、超长头部截断、大小写敏感漏检、`sametypesequence` 多段音标/HTML/XDXF 清洗及中文点按多字词非首字漏查问题；新增 `pp_dict_get_status()` 在查词浮层直出已启用外置词典名或未加载诊断原因，同步放宽无线传书接口长 UTF-8 文件名缓冲区。
  **Offline dictionary import compatibility, sparse indexing & diagnostics**: scan `/sdcard/Dicts` subdirectories recursively for `.pdict` and StarDict packs; add native O(1) dictzip `.dict.dz` chunk decompression and one-time streaming `.idx.gz` unpacking; switch StarDict to a `<=16 KB` PSRAM sparse block index supporting up to 2M entries with automatic `stardict_strcmp`/`strcmp` sort detection and zero idle FATFS handles (also unloading external dicts before TinyUSB MSC unmount); fix `.ifo` `synwordcount=` shadowing, case-insensitive/multi-case lookup, `sametypesequence` phonetic/HTML/XDXF decoding, and non-leading CJK character lookup; expose `pp_dict_get_status()` in the dictionary popover to show active external dictionaries or skip reasons, and widen Wi-Fi portal URL filename buffers for long UTF-8 names.

- **画质直流平衡、无白边锁屏、传书生态安全升级与阅读操控增强**：
  1. **墨水屏全刷直流平衡与无白边锁屏裁切**：整屏 `GC16` 与冷启首帧（非 8 灰阶速刷档）切换采用原厂 48 相直流平衡波形 `E0470_FULL_WAVEFORM`，根治裁剪波形连续白底 `+6` 相直流偏置导致的静置泛黑与前页透字（`DU`/`GL16` 维持裁剪快刷表）；新增 `pp_image_decode_cover_4bpp()` 等比铺满居中裁切（Aspect-Fill）解码器，使多图轮播壁纸与 EPUB/CBZ/FB2 内嵌真书封锁屏彻底消除四周白边；
  2. **无线管理台自动对时、局域网 OTA、安全护栏、mDNS 与轻量网页剪藏**：新增 `POST /api/time` 在手机打开传书页时静默同步浏览器 UTC 时间与时区偏移至 CW32L010 硬件 RTC（纯本地热点离线可用，校准顶栏时钟与 26 周热力图日期）；新增 `POST /api/ota` 流式局域网固件升级（复用 `<30%` 未充电低电拦截、`0xE9` 魔数预检、`OTA_WITH_SEQUENTIAL_WRITES` 边下边擦与纯 C 流式 `X-Pico-SHA256` 端到端校验）；新增按需启停 `http://picopure.local` mDNS 广播；为无线上传补齐 `/Fonts` 字体魔数预检（拦截 WOFF/WOFF2/损坏文件）、同名文件 `409 Conflict` 覆盖确认提示与可选 6 位随机配对码保护（含 3 次错码 3 秒冷却防爆破）；新增轻量 `POST /api/webclip` 网页剪藏存书与一键复制浏览器书签代码（Bookmarklet）；
  3. **阅读操控扩展、可选 SC7A20H 自动旋转与设置 3/3 硬件页**：阅读菜单顶沿新增展开态专属可点按进度直跳条（含章节刻度与 Jump Back 撤回，正文常态保持隐藏防误触）、Row 3 右侧新增「本章关键词搜索」(`PP_VIEW_CHAPTER_SEARCH`) 零堆分配检索与触控键盘直跳、CBZ 漫画动态展示「日漫左翻 (RTL) / 常规右翻 (LTR)」方向切换；设置页扩充至免滚动 3 页（「设备 3/3」），新增默认关闭零耗电的 SC7A20H 1.5 秒防抖自动横竖屏旋转、CW32L010 夜间充电指示灯开关、传书 6 位配对码开关、漫画默认方向、本地时区切换与两步确认「恢复默认偏好」（保留书库、ORD-1 阅读数据、已存 Wi-Fi 与 VCOM）；同步修复从书架长按 `KEY2` 进设置未重置回第 1 页的问题，宿主回归测试扩充至 513 项断言。
  **DC-balanced full GC16, full-bleed Aspect-Fill lockscreens, Wi-Fi portal upgrades & reader ergonomics**:
  1. **DC-balanced full GC16 & full-bleed lockscreens**: route full `GC16` and cold-boot frames (outside 8-gray fast mode) through the 48-phase DC-balanced `E0470_FULL_WAVEFORM` to eliminate idle background darkening and ghost bleed while keeping `DU`/`GL16` fast; add `pp_image_decode_cover_4bpp()` Aspect-Fill center-crop decoding for borderless rotating wallpapers and embedded EPUB/CBZ/FB2 book cover lockscreens;
  2. **Wi-Fi portal auto clock sync, LAN OTA, upload guardrails, mDNS & web clipping**: add `POST /api/time` to silently calibrate CW32L010 RTC and timezone offset from the mobile browser on portal open (works offline in SoftAP mode); add `POST /api/ota` streaming LAN firmware upgrades with `<30%` battery guard, `0xE9` check, sequential erase, and streaming `X-Pico-SHA256` verification; add on-demand `http://picopure.local` mDNS; enforce pre-commit `/Fonts` magic validation (blocking WOFF/WOFF2/corrupt files), `409 Conflict` overwrite prompts, and optional 6-digit session PIN auth (3-try / 3s cooldown); add lightweight `POST /api/webclip` article clipping and browser Bookmarklet generator;
  3. **Reader ergonomics, opt-in SC7A20H auto-rotate & Settings Page 3/3**: dock an interactive progress scrubber above the open Reader Menu (inactive during clean reading, with Jump-Back undo), add zero-heap chapter keyword search (`PP_VIEW_CHAPTER_SEARCH`), add dynamic CBZ Manga RTL/LTR toggling, and expand Settings to 3 non-scrolling pages (`设备 3/3`) adding opt-in 1.5s-debounced SC7A20H auto-rotation (powered down by default), PMU charging LED toggle, Wi-Fi PIN toggle, default CBZ direction, timezone switcher, and two-step Reset Preferences (preserving books, ORD-1 records, Wi-Fi vault & VCOM), backed by 513 host test assertions.

## v2.1.5 · 墨简 (PicoPure) · 2026-11-30

- **睡眠开屏体验升级、显示/交互增强与设置页字重修正**：
  1. **休眠与开屏升级**：新增「黑底竖排大字」与 `/sdcard/wallpapers/` 多图轮播锁屏，配合 `/sdcard/.picopure/cache/lock_cache.raw` 4bpp 预渲染缓存实现零解码瞬时锁屏；新增「两级阶梯休眠（30 分钟内 Light Sleep 秒醒，超时自动转 CW32L010 零功耗断电）/ 快速睡眠 / 深度关机」三档策略，并在真机 HAL 加固 Light Sleep `IOE_INT` 卡低防空转兜底、唤醒后 `CST836U` 3 次退避重试与 `SY7636A` 上电重试；新增基于 `E0470_FOLLOW_WAVEFORM`（8 帧短跟随 DU）的可关闭 3 步开屏水墨过渡动画；
  2. **显示、操控、OTA 防护与书架检索**：新增输出级深色反色模式（支持设置页与阅读菜单顶条一键切换，并在摄影壁纸/真书封/黑底竖排锁屏自动暂免反色防负片）、`E0470_GRAY8_WAVEFORM` 8 灰阶 30 相速刷档、侧边实体电源键阅读翻页开关（短按翻页、长按锁屏）、全局任意活跃页长按左键 `KEY1` 立即 `GC16` 清残影、本地 OTA `<30%` 低电拦截（未充电禁止刷写），以及书架 5 维排序（状态分组/最近阅读/阅读进度/添加时间/书名）与长按/阅读菜单收藏（`★`，双备份于 `/ReadingData/favorites.txt`）；
  3. **设置页视觉一致化与 2 页极简布局**：修复设置页第 1 项与第 6 项标题错误传 `weight=1` 导致比其余项更粗的问题，统一所有设置项标题为标准字重 (`weight=0`)，并在顶栏新增「进阶设置 ▶ / ◀ 基础设置」免滚动单页切页胶囊与视觉缓存清理入口。
  **Sleep/boot experience overhaul, display/control upgrades & Settings weight fix**:
  1. **Sleep & boot upgrades**: add "Dark Vertical Title" and rotating `/sdcard/wallpapers/` lockscreens backed by a pre-rendered 4bpp `lock_cache.raw` cache; add 3 sleep power strategies (30-min Hybrid light-to-deep, fast Light Sleep, and immediate CW32 zero-power Deep Sleep) with stuck-`IOE_INT` rejection backoff plus post-wake `CST836U` & `SY7636A` retries in `board_read_pico.c`; add a toggleable 3-frame ink boot reveal powered by `E0470_FOLLOW_WAVEFORM`;
  2. **Display, controls, OTA guard & bookshelf filters**: add output-stage Dark Mode (toggled in Settings or Reader Menu header, automatically suspended on photo/cover/dark-vertical lockscreens), fast 8-gray 30-phase waveform (`E0470_GRAY8_WAVEFORM`), optional side Power-key page turning in Reader, global long-press `KEY1` instant `GC16` ghosting clear, `<30%` unplugged battery gate for local OTA, and 5-way bookshelf sorting plus book favorites (`★`, persisted to `/ReadingData/favorites.txt`);
  3. **Settings typography & 2-page single-screen layout**: fix unintended bolding (`weight=1`) on Settings rows 1 & 6 so all row titles share uniform regular weight (`weight=0`), and add a non-scrolling topbar page switcher (`基础设置` / `进阶设置`) with a lockscreen/cover cache purge action.
- **USB U 盘与浏览器刷机可靠性**：修复 USB MSC 退出后的 TinyUSB/SDMMC 清理与内部 USB PHY 恢复；等待本地 SD 卡操作完成后再交给电脑，避免并发访问。浏览器刷机改为跳过长段 `0xFF` 空白并按有效 Flash 区间分段写入，保留设置模式显式重置 OTA 引导槽，避免擦写空白区导致超时。
  **USB MSC and browser flashing reliability**: clean up TinyUSB/SDMMC state and restore the internal USB PHY on exit; wait for local SD operations before handing the card to the host. The browser flasher now skips long `0xFF` gaps and writes valid Flash ranges separately, while explicitly resetting OTA metadata in keep-settings mode to avoid timeouts on blank regions.

## v2.1.4 · 墨简 (PicoPure) · 2026-11-29

- **全链路流畅度与刷屏响应深度优化**：
  1. **翻页零 I/O 阻塞与防抖落盘**：将阅读翻页路径改为「先提交刷屏、后防抖合并落盘」（每 5 页或闲置 3 秒落盘，切章/进菜单/休眠/低电/退书架强制 flush，并在内存缓存本书摘录列表与累计阅读时长），同时对活跃交互事件做 15 秒 PMU I2C 节流（空闲定时巡检仍实时检测 3% 低电），大幅降低翻页起手延迟与 Flash 磨损；
  2. **四向 16×16 分块旋转、FAST 扫描 DU 与局部脏区重绘**：将 `board_read_pico.c` 中 `sync_dirty_to_epdiy_fb()` 升级为 16×16 栈上分块转置与 O(1) 物理脏框计算（消除竖屏 608B 跨步 PSRAM Cache Miss 与半字节 RMW），纯黑白 `EPD_REFRESH_FAST_DU` 与唤醒徽标启用实测稳定的 `READ_PICO_EPD_SCAN_FAST`（`prefill=64` + 欠载自动回退 `FULL`）并 30 秒缓存 SY7636A 温度；`pp_canvas_blit_4bpp()` 新增奇偶对齐整行 `memcpy` 快路径；设置页与字体面板焦点移动/调参改为局部脏区重绘；
  3. **双区乒乓 2-Way 字形缓存、流式窗口复用与空闲下一页预取**：将字形池扩至 1.25 MB 并升级为 2-Way 组相联 + 双区乒乓半清淘汰、2048 槽 `advance` 缓存、8 KB 流式大字体/图书 `setvbuf` 缓冲与 256B alpha 查表混合；扩大并复用 TXT/MD/RTF 内存滑动窗口（免除每页重读 SD 与转码），新增刷后空闲 `pp_book_prefetch_next()` 预排下一页并预热字形，同步以 16.16 定点步进与片上 SRAM 直方图/抖动缓冲加速图像解码。
  End-to-end responsiveness & display pipeline optimization:
  1. **Zero-blocking page turns & debounced persistence**: commit the EPD frame before persisting progress (coalescing writes every 5 turns or after 3s idle, with mandatory flush on chapter jump/menu/sleep/cutoff/exit), cache active-book excerpts and cumulative read stats in RAM, and throttle PMU I2C polls to 15s during active input while keeping idle 3% cutoff checks live;
  2. **4-way 16×16 tiled rotation, FAST-scan DU & partial UI repaints**: replace strided pixel-by-pixel rotation in `sync_dirty_to_epdiy_fb()` with 16×16 stack-tiled transpose and O(1) dirty rects, use verified `READ_PICO_EPD_SCAN_FAST` (`prefill=64` with automatic `FULL` underrun fallback) for binary `DU` and wake hints plus 30s SY7636A temperature caching, add row-`memcpy` fast paths to `pp_canvas_blit_4bpp()`, and switch Settings/Font panel focus & row edits to partial dirty-rect commits;
  3. **Dual-bank 2-way glyph cache, stream window reuse & idle next-page prefetch**: grow glyph arena to 1.25 MB with 2-way set-associative ping-pong eviction, add a 2048-entry advance cache, 8 KB `setvbuf` buffers for streamed fonts/books, and 256B LUT alpha blending; reuse parsed TXT/MD/RTF stream windows across turns, add `pp_book_prefetch_next()` to pre-layout and warm next-page glyphs after paint, and accelerate image scaling/dithering with 16.16 fixed-point stepping and internal-RAM histogram/dither row buffers.
- **触控中断响应与刷屏期缓冲优化**：将 CST836U 触控采集升级为 `GPIO43 (INT)` 下降沿硬件中断驱动的独立任务（静止零 I2C 轮询，按下 8ms 高速追踪，刷屏 DMA 期间可缓冲最新 1 次有效点击/按键并自动保护电源键与长按逃生事件），冷启动显式开启 `0xFE00` 动态报点，放宽 `TAP_SLOP_PX` 至 44px 并消除 `29..63px` 短快点吞点死区与屏下三键短按额外抬手延迟，同时对 SY7636A / PMU / CST836U 共享 I2C 事务加互斥锁并严格遵守深睡禁触控红线。
  Upgrade CST836U touch & capacitive chin-key responsiveness: move input capture to a `GPIO43 (INT)` falling-edge interrupt-driven FreeRTOS task (zero idle touch I2C polls, 8ms active tracking, 1-event latest-tap buffering during EPD DMA refresh with Power/Long-press protection), explicitly set `0xFE00` dynamic report mode at cold boot, widen `TAP_SLOP_PX` to 44px while eliminating the `29..63px` fast-tap dead zone and extra short-press chin-key release lag, and guard shared I2C transactions with a mutex while keeping pocket-safe sleep hibernation intact.
- **多 Wi-Fi 扫描择优直连与硬件绑定加密备份（方案 B）**：修复无线传书 STA 连接未等待 `WIFI_EVENT_STA_START`、首次断开即放弃及 3 秒超时过短导致总是回退热点的问题；新增纯 C 零依赖 `pp_wifi_vault` 模块，支持保存最多 10 组 2.4GHz Wi-Fi（LRU 淘汰）、启动主动扫描并按信号强度/近期使用自动择优直连（零命中秒切 `APSTA` 本地热点），并在机身 NVS 主存外以本机 ESP32-S3 eFuse MAC 派生的 AES-256-GCM 密文原子备份至 `/sdcard/.picopure/wifi.enc`（与 `ORD-1` `/ReadingData/` 彻底隔离，全盘擦除重刷后自动恢复且防拔卡明文泄露）；升级传书网页端支持查看/管理已保存 Wi-Fi 列表（不回显密码）与扫描点选附近 2.4GHz Wi-Fi，补充 NIST SHA-256 / AES-256-GCM 向量与多 Wi-Fi 宿主回归测试。
  Multi-Wi-Fi scan-then-connect & hardware-bound encrypted SD vault: fix STA auto-connect failures by waiting for `WIFI_EVENT_STA_START`, adding retry + 7s connect/DHCP budget, and running a 2.4GHz scan before joining the strongest matching saved network (falling back immediately to `APSTA` SoftAP when none match); add pure-C `pp_wifi_vault` supporting up to 10 credentials with LRU eviction, dual NVS + hardware-UID-bound AES-256-GCM backup at `/sdcard/.picopure/wifi.enc` (isolated from `ORD-1` `/ReadingData/` for post-clean-flash recovery without plaintext exposure); upgrade `portal_ui.html.gz` with saved SSID management and nearby 2.4GHz scan picker, verified by NIST FIPS 180-4 / SP 800-38D and multi-Wi-Fi host tests.

- **休眠唤醒即时反馈与提速**：开机及浅睡唤醒阶段立即点亮 CW32L010 板载白灯（`hal_pmu_set_wake_led`），先读取片上 LittleFS 方向配置并在挂载 TF 卡前通过快速局部 DU 提交单步「正在唤醒 · 加载中…」提示（不消耗冷启清屏基准，首屏正文完成即释放白灯）；同步省去正常开机时的全总线 112 地址 I2C 盲扫，且冷启直达上次阅读页时跳过全量书架目录扫描。
  Add instant sleep-wake feedback and boot speedup: drive the CW32L010 onboard white LED immediately on wake (`hal_pmu_set_wake_led`), paint a single fast-DU "Waking..." badge after reading internal LittleFS orientation before SD mount (preserving the cold-boot GC16 baseline and clearing the LED once the first full frame commits), skip unconditional 112-address I2C bus scans when FCA9555 responds, and bypass full bookshelf scanning on direct cold resume.
- **全文读完收官浮层**：阅读页到达全书末页后再次向后翻页（按键 / 右侧点按 / 左滑），底部弹出轻量半屏「全书已读完」收官卡片（`PP_VIEW_BOOK_FINISHED_POPOVER`），提供「返回书架」与「留在末页」快捷入口。
  Add an end-of-book return sheet (`PP_VIEW_BOOK_FINISHED_POPOVER`): turning past the final page of any book opens a lightweight half-screen completion popover with direct "Return to Bookshelf" and "Stay on Last Page" actions.
- **电池内嵌充电闪电符号**：移除充电时百分比前的 `+` 前缀，改为在矢量电池图标内部居中绘制高对比度反差闪电符号，并拓宽顶栏右侧电量预留区，彻底消除充电态与顶栏按钮的重叠。
  Move the charging indicator inside the vector battery icon as a high-contrast internal lightning bolt (dropping the extra `+` prefix) and widen the top-right battery reserve so charging never overlaps adjacent topbar buttons.
- **大体积 EPUB 加载加速、插图/灯箱修复、干净文件名与内嵌真书封锁屏**：
  1. 扩容 EPUB 解析上限（ZIP 条目至 8192、Spine 与文本块至 2048、路径至 192B），新增末尾 1 KB 快速 EOCD 定位、FNV-1a 哈希查表、`zip_idx→spine` 反向索引、超大 OPF/NCX/章节弹性 PSRAM 提取、完整 `%XX` URL 解码及 EPUB 3 `nav.xhtml` 目录支持；
  2. 修复正文插图占位与灯箱空白问题：恢复 `512 KB` 图像/解压静态池、将 `tjpgd` 工作池提至 `8 KB`、把 `stb_image` 内存上限提至 `4 MB` 并按格式改用 1 通道灰度（JPEG）/ 2 通道灰+透明（PNG/GIF/BMP）降耗 50%–75%，并在解码前按静态池容量自动等比限幅（彻底解决 2x 灯箱解码失败空白）；
  3. 书籍展示名统一使用去除扩展名后的干净文件名（避免营销长标题与书名号，同时消除书架翻页时的 EPUB 拆包卡顿）；锁屏「书封」样式升级为优先展示 EPUB / CBZ / FB2 内嵌真实封面图，无封面书籍回退极简中式线装书封。
  Overhaul large EPUB loading, inline/lightbox image decoding, clean filename titles, and embedded lockscreen covers:
  1. Raise EPUB limits (8192 ZIP entries, 2048 spine/blocks, 192B paths) with fast 1 KB EOCD probing, FNV-1a hashed lookups, O(1) TOC-to-spine mapping, bounded PSRAM fallback for oversized OPF/NCX/chapters, full `%XX` percent-decoding, and EPUB 3 `nav.xhtml` TOC support;
  2. Fix inline figure placeholders and blank Lightbox screens by restoring `512 KB` inflate/image arenas, expanding `tjpgd` workspace to `8 KB`, switching `stb_image` fallback to 1-ch grey (JPEG) / 2-ch grey+alpha (PNG/GIF/BMP) with a `4 MB` cap, and auto-clamping decoded dimensions to the 4bpp arena (fixing 2x Lightbox);
  3. Display clean extension-stripped filenames across bookshelf, reader, and lockscreen (avoiding marketing blurbs and eliminating bookshelf EPUB peeks), and upgrade Book Cover lockscreen to display embedded EPUB/CBZ/FB2 cover art with minimalist thread-bound fallback.

## v2.1.2 · 墨简 (PicoPure) · 2026-11-29

- 设置页新增「开源致谢」引用项目卡片，支持触控与三键焦点操作，并按横竖屏自适应排版；同步修正阅读统计、句子摘录与 26 周热力图的规格描述，补充宿主回归覆盖。
  Add an Open-Source Credits card to Settings with touch and 3-key focus navigation and orientation-aware layout; reconcile the reading stats, sentence excerpts, and 26-week heatmap specifications, with host regression coverage.
- 完成核心排版、阅读数据存储、图书格式解析、字体/插图渲染及板级资源管理的本轮修整，并重新生成内置字库、无线管理台页面与上手手札资产。
  Refine core typesetting, reading-data storage, book parsing, font/image rendering, and board resource handling; regenerate the built-in font, Wi-Fi portal page, and welcome guide assets.
- 修正 ESP-IDF 6.1 固件构建中因无符号 glyph 下标冗余下界判断触发的编译错误。
  Fix the ESP-IDF 6.1 build error caused by a redundant lower-bound check on an unsigned glyph index.

## v2.1.1 · 墨简 (PicoPure) · 2026-11-29

- 修复全新擦除 Flash 刷入固件后无法开机进入页面的重大问题：
  1. 引导头与整包镜像修复：`sdkconfig.defaults` 恢复实测兼容 Zbit `ZB25VQ128` 全擦启动的 `DIO` 引导模式；`release-firmware.yml` 改为通过 `idf.py merge-bin` 生成合并镜像并由 `tools/build_firmware.py --verify-only` 强制校验 `DIO (0x02)`、`16 MB (0x4F)` 二级引导头与 `0x620000` `assets` LittleFS 分区完整性，`tools/build_firmware.py` 同步支持解析 `flasher_args.json` / `flash_project_args`、修正 ESP32-S3 引导头与追加 SHA-256 摘要；
  2. 浏览器烧录与复位修复：`web/installer.js` 在握手与烧录前同步 `16 MB` SPI Flash 容量参数，新增引导头 `DIO + 16MB` 自检修复与 SHA-256 重算兜底，并将刷后复位改为 ESP32-S3 原生 USB-Serial-JTAG 退出下载锁存复位序列（清零 `BOOT` 锁存后脉冲复位直入应用）；
  3. 栈溢出、内存与屏幕/PMU 初始化修复：将主任务栈提升至 `32 KB`，把约 `135 KB` 全局应用状态与大尺寸行/页/封面工作缓冲迁入 PSRAM（消除首次开机打开内置《墨简·上手手札》时 `16 KB` 主栈溢出），在 `board_read_pico.c` 锁定 `epdiy` 物理 `LANDSCAPE` 坐标系防止局部刷新二次旋转越界、补齐冷启动首次 `epd_clear()` + `GC16` 清屏基准与分区异常可视化诊断码，并修正 CW32L010 PMU 充电枚举与未就绪电量判读。
  Fix critical clean-erase boot failure on Read Pico hardware:
  1. Bootloader header & merged image packaging: restore `DIO` boot mode in `sdkconfig.defaults` for erased Zbit `ZB25VQ128` flash, generate `pico-os-merged.bin` via `idf.py merge-bin` in `release-firmware.yml` with strict `DIO + 16MB + assets` verification in `tools/build_firmware.py`, and add `flasher_args.json` parsing plus ESP32-S3 header + SHA-256 patching in `tools/build_firmware.py`;
  2. WebSerial flasher & USB-JTAG exit-download reset: sync `16 MB` SPI flash parameters in `web/installer.js`, add client-side `DIO + 16MB` bootloader header + SHA-256 normalization, and implement the ESP32-S3 native USB-Serial-JTAG exit-download reset sequence so the board boots straight into the app after flashing;
  3. Stack, PSRAM, EPD & PMU initialization: raise main task stack to `32 KB` and move `~135 KB` app state and multi-KB layout/page/cover scratch buffers off the stack/internal `.bss` into PSRAM, lock `epdiy` to `EPD_ROT_LANDSCAPE` to eliminate double-rotation rect underflow, perform cold-boot `epd_clear()` + `from_white` `GC16` sync with visible LittleFS fault codes, and fix CW32L010 `PMU_CHARGE_*` / `0xFFFF` SOC handling.

- 精简在线刷机页文案并统一全仓固件名称：重构 `web/index.html` 与 `web/style.css`，移除冗长卡片与重复问答段落，将三步刷机工作台提至首屏直达；将设备设置页、无线传书页、刷机页 `manifest.json`、三语 `README` 与文档中的固件名称统一规整为 **墨简 (PicoPure)**（保持 `pico-os-merged.bin` / `pico-os-app.bin` 产物路径与 `update.bin` 双兼容）。
  Streamline the browser flasher UI (`web/index.html`, `web/style.css`) into a concise above-the-fold 3-step workflow without redundant copy, and unify firmware naming and version strings across device UI, Wi-Fi portal, Web Flasher, READMEs, and docs as **墨简 (PicoPure)** while retaining `pico-os-merged.bin` / `pico-os-app.bin` + `update.bin` compatibility.

- 设置页新增「开源致谢」引用项目卡片并同步修正规格文档：在单页设置（`PP_VIEW_SETTINGS`）底栏右侧新增 `[开源致谢]` 入口（同步支持电容三键切换焦点与横竖屏自适应 1 列/2 列排版），集中展示对 `MindReset/read_pico_firmware`、`epdiy`、`ESP-IDF / TinyUSB / LittleFS`、`nothings/stb & ChaN TJpgDec`、`ChillDuanSans`、`CrossMux / kiikoread / Folio / Plato` 社区及 `chinese-xinhua / ECDICT / esptool-js` 的开源致谢与许可说明，并补充宿主回归测试；同步更新 `docs/01`、`docs/02`、`docs/04` 中关于 `ORD-1` 阅读记录与 26 周热力图的过期裁剪描述。
  Add an Open-Source Credits overlay to the Settings view (`PP_VIEW_SETTINGS`) and reconcile spec docs: add a `[开源致谢]` button to the Settings footer (accessible by both touch and 3-key focus cycling, with responsive 1-column portrait and 2-column landscape layouts) crediting `MindReset/read_pico_firmware`, `epdiy`, `ESP-IDF / TinyUSB / LittleFS`, `nothings/stb & ChaN TJpgDec`, `ChillDuanSans`, the `CrossMux / kiikoread / Folio / Plato` communities, and `chinese-xinhua / ECDICT / esptool-js`, covered by host regression tests; update stale non-goal descriptions in `docs/01`, `docs/02`, and `docs/04` to match the implemented `ORD-1` reading stats and 26-week heatmap.

## v2.1.0 · 墨简 (PicoPure) · 2026-11-29

- 扩展至 8 类电子书格式原生流式直读：在原有 `TXT` 与 `EPUB 2/3` 基础上，为 `pp_book` 新增无 DRM `Mobipocket`（`.mobi` / `.azw` / `.prc`，含 PalmDOC LZ77 解压与 EXTH UTF-8/GB18030 元数据）、`FictionBook 2.0`（`.fb2` / `.fb2.zip` / `.fbz`，含章节目录、`<body name="notes">` 页内注释与 `<binary>` Base64 内嵌图解码）、`Markdown`（`.md` / `.markdown`，支持 YAML Front-matter、多级标题目录与行内语法清洗）、`CBZ` 漫画归档（`.cbz`，自然序页码排序与 4bpp/1bpp 抖动）、离线网页（`.html` / `.htm` / `.xhtml`）与富文本（`.rtf`，支持 `\uN` 与 CP936 十六进制转义），同步支持无线管理台上传。
  Expand native streaming reader to 8 e-book formats: add DRM-free `Mobipocket` (`.mobi`/`.azw`/`.prc` with PalmDOC LZ77 decompression & EXTH metadata), `FictionBook 2.0` (`.fb2`/`.fb2.zip`/`.fbz` with section TOC, inline `<body name="notes">` footnotes, and lazy Base64 `<binary>` image decode), `Markdown` (`.md`/`.markdown` with YAML frontmatter, `#` TOC, and inline syntax cleanup), `CBZ` comics (`.cbz` with natural filename sorting), standalone `HTML` (`.html`/`.htm`/`.xhtml`), and `RTF` (`.rtf` with `\uN` & CP936 escapes) alongside `TXT` and `EPUB 2/3`.

- 智能自然句摘录、阅读记录与 26 周热力图及 TF 卡跨固件开放规范（`ORD-1`）：升级阅读页句子摘录浮层（`PP_VIEW_EXCERPT_POPOVER`），支持自动识别包含闭合引号的自然句、`◀上句` / `下句▶` / `◀前扩` / `后扩▶` / `选整段` 实时高亮预览、正文已摘录句子 `1px` 铅笔下划线回显，以及机身双签面板（`PP_VIEW_READING_STATS`）中的「金句摘录簿」（支持一键跳回原文与按条删除）；新增今日/累计活跃阅读时长、翻页数、连续打卡天数与近 26 周（182 天）5 阶灰阶阅读热力图（并新增第 5 种休眠锁屏样式 `PP_SLEEP_READING_HEATMAP`）；设计并实现零依赖纯文本开放规范 [`ORD-1`](READING_DATA_SPEC.md)，将 `SPEC_V1.txt`、`progress.tsv`、`daily_stats.tsv` 与 `excerpts.jsonl` 持久化至 `/sdcard/ReadingData/`（无卡自动镜像至 `LittleFS`，并同步输出 `/sdcard/读书摘录.md`），其他遵循该规范的固件可直接读取、继承和展示阅读记录与摘录。
  Smart sentence excerpting, reading analytics, 26-week heatmap & cross-firmware `ORD-1` open spec: add `PP_VIEW_EXCERPT_POPOVER` with quote-aware sentence detection, prev/next/expand/whole-paragraph adjustments, `1px` underline echo on reading pages, and an on-device Excerpt Notebook with jump-to-source and deletion; track per-book progress, active reading duration, daily streaks, and a 26-week (182-day) 5-level grayscale Reading Heatmap (selectable as `PP_SLEEP_READING_HEATMAP` lockscreen); persist all records under `/sdcard/ReadingData/` (`SPEC_V1.txt`, `progress.tsv`, `daily_stats.tsv`, `excerpts.jsonl` + `/sdcard/读书摘录.md`) per `docs/READING_DATA_SPEC.md` (`ORD-1`) for seamless cross-firmware interoperability.

- 向导式 WebSerial 浏览器刷机页升级（`web/`）：基于 `esptool-js` 重构 `web/index.html`、`web/style.css` 与 `web/installer.js`（保持 `web/manifest.json` 与 `release-firmware.yml` 完整兼容），新增固件六大核心特色展示、USB `VID 0x303A` 端口过滤（默认仅显示小纸 Pico 相关串口并提供兼容回退）、ESP32-S3 芯片/Flash 容量/MAC 实时识别与防误刷拦截、「全新纯净安装（擦除内置存储）」与「保留设置升级（跳过 `0x9000..0xF000` NVS 与 `0x820000+` `lfs_state`）」双模式选择、五阶段可视化进度条与可折叠串口日志，以及刷机完成后自动复位、唤醒与 TF 卡目录指引；宿主机回归测试扩充至 189 项 C 断言与 Node/Python 自动化校验。
  Guided WebSerial browser flasher upgrade (`web/`): rebuild `web/index.html`, `web/style.css`, and `web/installer.js` atop `esptool-js` (maintaining `web/manifest.json` compatibility with `release-firmware.yml`), adding a firmware feature showcase, `0x303A` USB port filtering for Read Pico, live `ESP32-S3`/Flash/MAC verification, selectable Clean Install vs Keep Settings Upgrade (preserving `nvs` and `lfs_state`), a 5-stage progress bar with transfer rate and collapsible console logs, and a post-flash wake & directory guide, backed by 189 C assertions and Node/Python regression checks.

## v2.0.0 · 墨简 (PicoPure) · 2026-11-29

- 全新架构重写为纯粹本地优先中文电子书阅读器固件 **墨简 (PicoPure)**：彻底移除旧版 24 格九宫格桌面及常驻 BLE / MQTT / RSS / OPDS / 网页抓取 / 手写便签 / 番茄钟组件，确立零平台依赖的 `board_hal` + `picopure_core`（MIT）双端 100% 共享架构，同时驱动小纸 Pico（ESP32-S3）真机与 macOS / Linux 桌面模拟器（`host_sim`）。
  Complete rewrite into **PicoPure (墨简)**, a pure local-first Chinese e-book reader firmware: remove the legacy 24-app launcher and BLE/MQTT/RSS/OPDS/Web/Sketch/Pomodoro bloat in favor of a zero-dependency `board_hal` + `picopure_core` (MIT) architecture shared 100% identically between Read Pico (`ESP32-S3`) hardware and the macOS/Linux desktop simulator (`host_sim`).

- 四主视图纯粹交互与单帧合并刷屏：收敛为书架（`PP_VIEW_LIBRARY`）、96% 屏占比沉浸阅读页（`PP_VIEW_READER`，含 4px 底沿章节刻度条）、阅读半屏快捷菜单与上预览下双签无滚动字体面板（`PP_VIEW_READER_MENU` / `PP_VIEW_FONT_SETTINGS`）、单页 6 项极简设置与零功耗防误触深睡（`PP_VIEW_SETTINGS` / `PP_VIEW_SLEEP`）；全系统实现 Coalesced Paint 单帧脏矩形合并、SY7636A 实时环境温补与刷完即断高压（`epd_poweroff()`），任意非书架视图长按 `KEY2` 一键直返书架，支持四向旋转（`0°/90°/180°/270°`）按键智能镜像与横屏双栏摊开书页。
  Four-view UX & Coalesced Paint pipeline: streamline navigation to Bookshelf, 96% screen-ratio Reader (with 4px Plato chapter tick bar), Quick Sheet & dual-tab live-preview Font Panel, and 6-item Settings + pocket-safe Deep Sleep; coalesce dirty rectangles into a single thermal-compensated scan followed immediately by `epd_poweroff()`, enforce Global Escape (`KEY2` 500ms hold -> Bookshelf), and support `0°/90°/180°/270°` key mirroring plus `1216 × 684` two-column spread.

- W3C `CLReq` 中文精排、TXT/EPUB 2/3 双流式引擎、35MB 流式字库与离线词典：内置段首两格缩进与野生空白清洗、避头尾回溯与微两端对齐、连续全角标点半宽挤压、中西文 `0.22em` 盘古间距与破折号/省略号保连；支持百兆 `UTF-8`/`GB18030`/`UTF-16` TXT 秒开与硬回车重接、EPUB 2/3 单章流式解析与 `<dc:title>` 提取、`>= 48 × 48 px` 页内免跳转脚注弹窗、`Jump Back` 撤回锚点、四阶段 `4bpp`/`1bpp` 插图抖动与 `1x`/`2x` 横屏看图灯箱；支持 35 MB `.ttf/.otf/.ttc` 按需流式字形光栅化、4 档不改字宽合成加粗、4 档黑度/二值化、`< 3 ms` `.pdict`/StarDict 正向最大匹配离线查词与 `/sdcard/读书摘录.md` 一键导出。
  W3C `CLReq` CJK typesetting, streaming TXT/EPUB 2/3, 35 MB font streaming & offline dictionary: implement 2em indent with leading-space cleanup, Kinsoku backtracking + micro-justification, Yakumono punctuation squeezing, `0.22em` Pangu spacing, and atomic `——`/`……`; add sliding-window `UTF-8`/`GB18030`/`UTF-16` TXT with hard-wrap unwrapping, per-spine EPUB 2/3 with `<dc:title>`, `>= 48 × 48 px` inline footnote popovers, `Jump Back` undo, 4-stage `4bpp`/`1bpp` dithered figures, and `1x`/`2x` Lightbox; add streamed `glyf` rendering for 35 MB `.ttf/.otf/.ttc` fonts, 4-level synthetic bold, 4-level contrast, `< 3 ms` `.pdict`/StarDict forward max-match lookup, and `/sdcard/读书摘录.md` export.

- 免折腾协同、双备份抗掉电与安全守护：支持 TinyUSB MSC 免装驱动 USB-C U 盘模式、按需双二维码无线传书管理台（平时 `0 mA` 断电，5 分钟无传输自动关断）、确定性 `96 × 132` 极简中式线装书封 `.cov`、阅读进度双备份（SD `.pos` + LittleFS `last_session.bin`）、`RTC_NOINIT` Crash Guard 安全恢复、`<= 3%` 低电安全关断护池、`/sdcard/update.bin` 带回滚纯本地离线升级，以及 122+ 项断言宿主机回归测试套件。
  Seamless transfer, dual-backup resilience & hardware safety: add driverless TinyUSB MSC mode, on-demand dual-QR Wi-Fi portal (`0 mA` idle, 300s auto-off), deterministic `96 × 132` `.cov` thread-bound covers, dual-backup anchors (`.pos` + LittleFS `last_session.bin`), `RTC_NOINIT` Crash Guard, `<= 3%` critical battery cutoff, rollback-safe `/sdcard/update.bin` local OTA, and a 122+ assertion host regression suite.

## v1.0.9 · 2026-11-27

- 新增全系统顶部边缘下滑快捷控制中心（`ui_quick_menu`）：在任意非独占 PMU 页面从屏幕顶边（`y < 58`）向下拉动（或在桌面点按顶部状态栏），即可在不退出当前图书、联网会话或手写画布的前提下展开控制中心；提供实时本地时钟/日期时区（点按直达校准并返回原页）、电量百分比/电压与存储状态、6 项快捷开关（蓝牙伴侣、全局静音、充电指示灯、拿起唤醒、自动锁屏时长循环、锁屏样式循环）、5 项阅读与显示即时调节（默认字号 `±4`、刷新档位、阅读栏模式、阅读方向）以及 4 项快捷动作（全屏强刷、立即锁屏、无线传书、回到桌面/打开图书），收起时自动将阅读变更实时同步至活动图书页并以整屏 `GC16` 恢复。
  Add system-wide top-edge pull-down Quick Control Menu (`ui_quick_menu`): swipe down from the top bezel (`y < 58`) on any non-`holds_pmu` page (or tap the Home top status bar) to open the overlay without leaving the active book, Wi-Fi session, or sketch canvas; includes live local clock/timezone (tap to calibrate and return), battery %/voltage and storage summary, 6 quick toggles (BLE, global mute, charge LED, pickup wake, auto-sleep cycle, lock-screen saver cycle), 5 live reader/display controls (font size `±4`, refresh profile, HUD mode, orientation), and 4 quick actions (full GC16 clean, lock, Wi-Fi transfer, Home/Books), syncing active reader layout on dismiss with full-screen `GC16`.

- 新增五步交互式初始使用引导（`app_onboarding`）：首次开机（或擦除 Flash 刷机后）自动进入，涵盖时区调节与手动时钟校准、屏下三键与底部触控说明带图解、顶部下滑控制中心与手势互动体验、无线传书/蓝牙伴侣与外置完整中文字库提示、以及锁屏休眠模式与屏保个性化配置；支持左/右滑屏、`KEY1`/`KEY3` 与任意步一键跳过，并可在「设置 → 设备与诊断 → 新手使用引导」随时重新查看。
  Add 5-step interactive first-run Onboarding Guide (`app_onboarding`): launches automatically on first boot (or after erasing NVS) covering timezone & manual clock calibration, physical 3-key & bottom touch hint-strip diagram, interactive top pull-down Quick Control Menu & gesture walkthrough, Wi-Fi/BLE transfer & external CJK `.ttf` font guidance, and sleep/saver setup; supports swipe/`KEY1`/`KEY3` paging, 1-tap skip, and reopening anytime from Settings → Device & Diagnostics.

- 完善桌面、系统设置、伴侣协议与内置字库：为九宫格桌面（`app_pico_home`）新增分钟与电量变化驱动的顶栏局部 `DU` 实时刷新（不重置自动休眠计时）；在「设置 → 显示与阅读」补齐阅读方向、翻页手势、书架视图与漫画方向开关，在「设置 → 设备与诊断」新增两步确认「恢复默认偏好」（保留 PMU VCOM、已存 Wi-Fi 与图书笔记）；为局域网 `/settings` 与蓝牙 `settings_get`/`settings_patch` 补齐全部 7 项阅读栏/排版/书架/漫画字段及 `open_app` 的 `feeds`/`files` 目标；重新生成 `builtin.ttf` 修复缺字并达成 100% 界面字形覆盖。
  Polish Home launcher, Settings, companion protocols, and built-in font: add minute- and battery-change driven local `DU` status-bar updates on `app_pico_home` without resetting idle sleep; add reader orientation, gesture, shelf view, and CBZ direction controls to Settings → Display & Reading plus two-step confirmed Reset Preferences to Defaults in Settings → Device & Diagnostics (preserving PMU VCOM, saved Wi-Fi, and books/notes); expose all 7 reader HUD/typography/shelf/CBZ fields on HTTP `/settings` and BLE `settings_get`/`settings_patch` plus `feeds`/`files` targets on BLE `open_app`; regenerate `builtin.ttf` to 100% UI glyph coverage.

## v1.0.8 · 2026-11-25

- 合并底部触控导航与屏下三键说明带，简化全仓页面布局：在 `ui_menu` 与 `app_loop` 中为底部三键说明带（`y = 1168..1215`）增加触控命中，点按/500 ms 长按非空格与屏下三键共用同一套短/长按路由，空位吸收误触不透传，全屏阅读隐藏态正常透传；移除图书、文件管理、订阅书库、网页阅读、传书选网、字体管理、设置、我的看板与 Agent 历史页中与说明带重复的翻页/返回触控底栏，补齐各页 `key_hints` 与左右滑翻页，释放约 100 px 纵向内容空间。
  Merge bottom touch navigation into the physical key-hint strip across apps: add touch hit-testing for the bottom key-hint strip (`y = 1168..1215`) in `ui_menu` and `app_loop` so tapping/500 ms holding non-empty cells shares the `KEY1/2/3` short/long pipeline while blank cells absorb taps and fullscreen hidden strips pass through; remove duplicate paging/return touch bars across Book, Files, Feeds, Web, Transfer, Font Picker, Settings, Personal, and Agent pages, complete `key_hints` and swipe paging, and reclaim ~100 px of vertical content space.

- 图书书架新增多条件筛选与排序：点击书架顶栏左上角「筛选」进入独立筛选面板，支持自由组合阅读状态（全部 / 未读 / 在读 / 已读完）、图书格式（全部 / EPUB / TXT / MD / CBZ）与存储位置（全部 / TF 卡 / 内置），并实时展示全书架阅读状态统计与匹配数量；排序方式扩展为 4 档（按名称 / 按最近 / 按进度 / 按大小），顶栏快捷排序与筛选面板同步联动。
  Add multi-condition bookshelf filtering and sorting: tap “筛选” in the top bar to open the dedicated Filter view combining reading status (All / Unread / Reading / Finished), file format (All / EPUB / TXT / MD / CBZ), and storage (All / TF / Flash) with live library counts; expand sorting to 4 modes (Name / Recent / Progress / Size) synced between the top bar and filter view.

- 校时与 PMU RTC 漂移防护：完善 SNTP 同步回调与 PMU 软睡/开机时间漂移校验，并补齐主机回归测试。
  Improve SNTP sync callback and PMU RTC drift guard across sleep/boot cycles, with host regression tests.

## v1.0.7 · 2026-11-25

- 修复图书页「最近阅读」卡片在读完书籍返回书架或管理删书/清进度后错显另一本未打开 0% 书籍的问题：`app_book` 新增 `resolve_recent_index()`，改为统一依据持久化的 `book_progress_last_path()`（或尚未落盘的脏待保存进度）解析最近阅读下标，不再在 `scan_shelf()` 重建列表或 `manage_apply()`/`batch_apply()` 压缩列表后沿用失效旧下标；同时 `shelf_has_recent_card()` 增加 `has_progress` 校验并补充宿主回归测试。
  Fix the Book shelf “Recent Reading” card showing an unrelated unopened 0% book after finishing a book and returning to the shelf (or after deleting/clearing books): add `resolve_recent_index()` in `app_book` to resolve the recent card solely from `book_progress_last_path()` (or dirty pending progress) instead of reusing a stale array index across `scan_shelf()` rebuilds or `manage_apply()`/`batch_apply()` compactions, guard `shelf_has_recent_card()` with `has_progress`, and add host regression tests.

- 我的看板新增阅读热力图并支持设为锁屏内容：在 `reading_stats` 新增独立 NVS 按日滚动窗口（近 26 周 / 182 天），随图书阅读时长自动按本地日期累计并统计当前连续阅读、最长连续、今日时长与已读天数；在「我的看板」新增 26 周 5 阶灰度阅读热力图卡片（默认开启，支持在「配置看板」中开关），点按卡片可进入 18 周大格详情页并一键「设为锁屏内容」；锁屏样式新增 `阅读热力图`（`saver_style = 4`，不依赖 TF 卡或 Wi-Fi），同步扩展「配置看板」「设置 → 睡眠与屏保」、本地定时看板及 HTTP/BLE 配套设置校验（`saver_style` 0..4、`dashboard_items` 0..31）。
  Add reading heatmap to Personal Dashboard and lock-screen styles: persist a 26-week (182-day) daily reading log in `reading_stats` NVS with streak, peak, and active-day stats; add a 5-level grayscale heatmap card to Personal Dashboard (toggleable via `dashboard_items` bit 4) with tap-to-open 18-week detail view and 1-tap “Set as Lock Screen”; add the `APP_SAVER_HEATMAP` (`saver_style = 4`) lock face independent of SD/Wi-Fi, and update Settings, local ambient dashboard, and companion HTTP/BLE validation (`saver_style` 0..4, `dashboard_items` 0..31).

## v1.0.6 · 2026-11-25

- 配套客户端阅读数据备份与恢复接口（逐书进度、书签/摘录与累计阅读统计）：
  1. 逐书阅读进度备份与恢复：`GET /books` 在阅读进度中补齐逐书字号 `px`；新增 `PUT /books/progress?name=<urlenc>`（PIN 鉴权），按实际文件大小严格校验并写回 NVS 进度、可选设为最近自动续读图书（`set_last`），写入前通过 `book_progress_invalidate_watch()` 自动失效阅读页旧待保存缓存；
  2. 书签与摘录原子恢复：新增 `PUT /notes?name=<urlenc>`（PIN 鉴权），兼容直接回传 `GET /notes?...&format=json` 导出的结构化 JSON，按文件大小校验后通过 `book_notes_save()` 原子写回隐藏 sidecar（传入空数组 `[]` 清空该书笔记）；
  3. 累计阅读统计备份与恢复：新增不依赖 TF 卡的 `GET /stats` 与 `PUT /stats`（PIN 鉴权），支持 `replace`（覆盖/传 `null` 清除）与 `merge`（累计时长取较大值、空项补全）两种恢复模式，并在 `GET /stats` 与 `GET /dashboard` 中补齐 `last_book_path`；`GET /info` 同步暴露 `book_progress_write_enabled`、`notes_write_enabled`、`stats_enabled`、`stats_write_enabled` 能力开关。
  Companion reading-data backup & restore APIs (per-book progress, bookmarks/excerpts, and cumulative stats):
  1. Per-book reading progress: include per-book font size `px` in `GET /books` and add PIN-protected `PUT /books/progress?name=<urlenc>` with strict file-size verification, optional `set_last` auto-resume update, and `book_progress_invalidate_watch()` to prevent stale reader caches from overwriting restored progress;
  2. Atomic bookmarks & excerpts restore: add PIN-protected `PUT /notes?name=<urlenc>` accepting the structured JSON exported by `GET /notes?...&format=json` with file-size validation, atomic `book_notes_save()` writes, and empty-array clearing;
  3. Cumulative reading stats: add SD-independent `GET /stats` and PIN-protected `PUT /stats` supporting `replace` (overwrite / `null` clear) and `merge` (keep larger total and fill empty fields), expose `last_book_path` on `GET /stats` and `GET /dashboard`, and advertise `book_progress_write_enabled`, `notes_write_enabled`, `stats_enabled`, and `stats_write_enabled` in `GET /info`.

## v1.0.5 · 2026-11-24

- 阅读页底部进度条防误触优化：正文阅读态下（工具栏关闭且底部信息栏开启时）点按底部栏区域不再直接触控跳转进度或触发翻页/工具栏，避免阅读过程中误触；打开阅读工具栏后仍可点按底部进度条跳转进度，并补充宿主回归测试与文档说明。
  Prevent accidental touches on the reader bottom progress bar: during clean reading (toolbar closed with bottom bar enabled), taps on the bottom bar are ignored instead of seeking progress, turning pages, or toggling the toolbar; tapping the progress track to seek remains available while the reader toolbar is open, with host regression tests and updated documentation.

## v1.0.4 · 2026-11-23

- 修复局域网与设备热点无法连接及联网应用进页缓慢问题：
  1. 消除传书网页加载 `GET /feeds` 触发的 HTTPD 栈溢出（原回调栈累计约 21 KB 超过 16 KB 栈上限）：将 `feeds_store`、`web_bookmarks`、`app_transfer` 回调数组及 `read_pico_transfer` 大型请求缓冲全部迁至 PSRAM；
  2. 回收约 27 KB 内部 DRAM 并减轻碎片：将 `app_feeds` 订阅源/导航表（~10.2 KB）与 `app_web` 收藏表（~6.4 KB）改为进页分配 PSRAM、离页释放，HTTPD 栈降至 12 KB、主任务栈调整为 18 KB、`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 调整为 `512`，并在 `read_pico_transfer_start()` 增加阶段与内部堆诊断日志；
  3. 消除进页 3 秒卡顿与阻塞扫描：修复 `read_pico_ble` 中 `nimble_host_task()` 在 `nimble_port_freertos_deinit()`（内部 `vTaskDelete(NULL)` 不返回）之后才释放 `s_host_stopped_sem` 导致的每次停 BLE 必卡满 3 秒超时；将 `app_web` / `app_feeds` / `app_agent` 的 `network_start()` 延后至首帧渲染后的 `on_tick()`；单网络已保存时跳过 `choose_saved_network()` 全信道扫描；将 `app_feeds` 纳入 Wi-Fi 页管理并延后离页 BLE 恢复以避免直跳反复启停。
  Fix LAN / SoftAP connection failures and slow opening of Wi-Fi apps:
  1. Fix the ~21 KB HTTPD task stack overflow triggered when the transfer page loads `GET /feeds` by moving `feeds_store`, `web_bookmarks`, `app_transfer` list buffers, and large `read_pico_transfer` request buffers to PSRAM;
  2. Reclaim ~27 KB internal DRAM and reduce fragmentation by allocating `app_feeds` source/nav tables (~10.2 KB) and `app_web` bookmarks (~6.4 KB) in PSRAM only while active, lowering HTTPD stack to 12 KB, main task stack to 18 KB, and `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` to `512`, plus stage/heap diagnostics in `read_pico_transfer_start()`;
  3. Eliminate the 3-second stall when entering Wi-Fi apps by signaling `s_host_stopped_sem` before `nimble_port_freertos_deinit()` (which calls `vTaskDelete(NULL)` and never returns), deferring `network_start()` out of `on_enter()` to `on_tick()` in `app_web`/`app_feeds`/`app_agent`, skipping the blocking Wi-Fi scan in `choose_saved_network()` when only one network is saved, tracking `app_feeds` in `ble_service`, and deferring BLE resume on page exit to `app_ble_poll()`.

## v1.0.3 · 2026-11-23

- 修复图书「纯净」刷新档位静置约 1 分钟后背景逐渐泛黑、透出前几页文字残影的问题：在 `display` 新增 `update_display_full_with()`，将图书阅读的 `GC16` 翻页（纯净模式每页、均衡/极速周期清屏与切章）及全刷路径改用原厂完整 48 相直流平衡波形 `E0470_FULL_WAVEFORM`，消除裁剪版 `GC16` 连续触发时白底（`15→15`）累积 `+6` 相直流偏置导致的电荷回弹与前页透字，并补充主机显示与波形直流平衡回归测试。
  Fix book reader background darkening and prior-page ghost bleed after ~1 minute idle in Clean refresh mode: add `update_display_full_with()` in `display` and route book `GC16` page turns (Clean every turn, Balanced/Fast periodic clean, chapter turns) and full refreshes through the unmodified 48-phase DC-balanced `E0470_FULL_WAVEFORM` instead of the asymmetrically trimmed `GC16` LUT (+6 net white phases on `15→15`), with host display and DC-balance regression tests.

## v1.0.2 · 2026-11-23

- 图书书架排版与分页交互修复：修复顶部扫描告警（如「部分目录或文件不可读，请检查后重扫」）与首行书籍及「最近阅读」卡片重叠的问题；在 `ui_kit` 新增禁用态按钮原语 `ui_draw_button_disabled()`，书架/目录/管理页首末页（含仅有一页时）的「上一页」「下一页」自动置灰且不可点击、不再触发无效刷屏。
  Fix Books shelf notice layout and inactive pagination buttons: reserve top notice space so scan warnings never overlap the first book row or Recent Reading card; add `ui_draw_button_disabled()` in `ui_kit` so inactive Prev/Next buttons on single-page or boundary pages render grayed out and ignore presses/taps without triggering redraws.
- 首页页码指示与阅读翻页精简：首页底部当前页指示由黑色实心方块改为黑色实心圆圈（非当前页同步为同心空心圆）；移除易残留黑色竖条纹的波前翻页动效及其「排版与显示」「设置 → 显示与阅读」中的相关选项，阅读翻页统一按刷新档位直走标准 `GC16` / `GL16` / `DU`。
  Home indicator and reader page-turn cleanup: draw the active home page dot as a filled black circle (with concentric hollow circles for inactive pages) instead of a square; remove the wavefront page-turn animation that left vertical black stripes along with its Typography and Display Settings toggles so reader turns always use clean `GC16` / `GL16` / `DU` refreshes.

## v1.0.1 · 2026-11-23

- 修复点击「图书」在提示“初始化内置存储…”后闪退回桌面（主任务栈溢出重启）：将书架封面绘制 `draw_book_cover_box()` 中 14 KB 缩略图缓冲及 EPUB 封面提取 `book_epub_extract_cover()` 的路径与 XML 缓冲从主任务栈移至 PSRAM 复用/分配，并将 `CONFIG_ESP_MAIN_TASK_STACK_SIZE` 提升至 `24576`，同时补充主机栈帧门禁与 EPUB 封面提取回归测试。
  Fix Books crashing back to Home after “Initializing internal storage…”: move the 14 KB cover thumbnail buffer in `draw_book_cover_box()` and the path/XML buffers in `book_epub_extract_cover()` off the main task stack into PSRAM, raise `CONFIG_ESP_MAIN_TASK_STACK_SIZE` to `24576`, and add stack-frame and EPUB cover extraction regression tests.

## v1.0.0 · 2026-11-23

- 屏下三键导航、8 层返回栈与 24 格三页九宫格桌面重构：彻底移除旧全屏应用列表（`ui_menu`）与二级「系统工具」聚合页，将全部 24 个应用与工具配齐极简线框图标平铺为 3 页 3×3 宫格（9 + 9 + 6）并统一顶部状态栏（时间 · 小纸 Pico · 电量）；取消右下角方框菜单把手，底栏触控区恢复全宽 604 px，最底部新增三等分屏下按键说明带；多页列表短按 `KEY1` 在第 2+ 页翻上一页、第 1 页返回，长按 `KEY1` 跨页直接返回上级，任意页长按 `KEY2`（500 ms）全局回桌面第 1 页（首页无动作防误锁）；全系统去除冗余尾部英文。
  Navigation, 3-key contract & 24-app 3-page grid launcher: remove the full-screen `ui_menu` list and `app_system_tools` hub, arrange all 24 apps with minimalist wireframe icons across 3 pages of 3×3 grids (9 + 9 + 6) with a unified top status bar, remove the bottom-right menu handle so touch action bars reclaim the full 604 px width above a 3-column physical key-hint strip, add an 8-level navigation stack, map multi-page short `KEY1` to Prev/Back and long `KEY1` to direct Back, map long `KEY2` (500 ms) globally to Home Page 1 (no-op on Home Page 1), and strip redundant trailing English labels system-wide.
- 阅读器、中文排版与长按文本摘录升级：新增顶部状态栏（时间 · 书名 · 电量）与底部信息栏（章节 + 进度）双开关 HUD（双关即真全屏白纸阅读）；新增基于 `continuous_du` 的波前融合翻页（`关闭` / `波前极速` [默认] / `波前+润色`）；精修中文避头尾规则、2–3 码点连体标点保护、非段末行温和齐行、可配段间距与段首两格缩进；正文长按（500 ms）触发智能选句摘录（支持前扩句 / 后扩句 / 选整段 / 点选另一句连选与保存），并在正文渲染时为已有摘录绘制下划线回显。
  Reader HUD, wavefront turns, Chinese typography & long-press excerpts: add independent top/bottom HUD toggles (both off = pure fullscreen), add `continuous_du` wavefront page-turn animation (`off` / `fast wavefront` [default] / `wavefront + polish`), refine Chinese kinsoku, 2–3 codepoint punctuation-group protection, gentle justification, paragraph gap and 2-em indent, and replace body long-press with smart sentence highlighting/expansion/saving plus saved-excerpt underline echo.
- 书架封面缓存、锁屏当前书封面与 CBZ 漫画原生连翻：移除「继续上次阅读？」阻塞弹窗改为书架顶部常驻「最近阅读」卡片，支持 3×2 封面网格与紧凑列表一键切换，自动提取 EPUB/CBZ 封面并落盘 `.covers` 缩略图与 `lock_current.4bpp` 极速锁屏缓存；锁屏样式新增 `当前书封面`（`saver_style = 3`，含精装纸书与内置图兜底）；CBZ 漫画走全屏原图连翻路径并内置 4×4 Bayer 16 级灰阶有序抖动与下一页后台预解。
  Bookshelf cover grid, lockscreen book cover & native CBZ manga mode: replace the blocking resume modal with a permanent top Recent Reading card, add 1-tap 3×2 cover grid / compact list toggle backed by EPUB/CBZ cover extraction and `.covers` caching, add Current Book Cover lockscreen style (`saver_style = 3`) using fast `lock_current.4bpp` with paperback fallback, and add native fullscreen CBZ manga reading with 4×4 Bayer dithering, manga left/right paging, and next-page pre-decoding.
- 新增 TF 卡文件管理独立应用与 OPDS 1.2 / RSS 2.0 订阅书库：新增 `app_files` 与 `files_ops` 模块，支持目录树浏览、排序、隐藏项开关、新建目录、同卷移动、迭代栈非空目录删除、图片预览设壁纸、文本预览及五项安全护栏（生效字体回退、书架联动清理、防路径穿越、512 项上限、拔卡中断）；新增公共流式 XML 解析底座 `xml_tok`、独立命名空间 `rp_feeds` 的 `feeds_store`（密码绝不回显）、完整 `app_feeds` 页面（RSS/Atom 分页正文阅读与存书、OPDS 多级目录/分页与流式下载到书架并立即阅读、`/sdcard/feeds/` 离线缓存），并在传书网页与 HTTP API 新增 `GET / POST / DELETE /feeds`。
  Standalone TF file manager & OPDS 1.2 / RSS 2.0 feeds: add `app_files` + `files_ops` (browsing, sorting, hidden toggle, mkdir, rename move, iterative tree delete, image preview/wallpaper, text preview, and all 5 safety guardrails), plus shared `xml_tok`, dedicated `rp_feeds` `feeds_store` (redacted credentials), full `app_feeds` (RSS/Atom reading & save-to-shelf, OPDS catalog browsing & streaming book download with instant open, offline cache under `/sdcard/feeds/`), and `GET / POST / DELETE /feeds` in Transfer HTTP API and web UI.

## v0.1.29 · 2026-11-22

- 修复自定义锁屏壁纸不满屏与四周留边问题：新增 `book_image_decode_cover()`，在 PNG、基线 JPEG 与回退解码路径统一按屏幕全尺寸（`684 × 1216`）执行等比铺满并居中裁切，替代原先受限于电子书插图上限（`648 × 1000`）的解码与仅缩不放绘制逻辑，使任意比例与分辨率的锁屏图片都能无白边铺满整屏并保留清晰度。
  Fix borders around custom lock-screen wallpapers: add `book_image_decode_cover()` across PNG, baseline JPEG and fallback decoders to aspect-fill and center-crop directly to full screen size (`684 × 1216`) instead of decoding inside the `648 × 1000` book-illustration cap without upscaling, eliminating top/bottom/left/right margins while preserving sharpness.

## v0.1.28 · 2026-11-22

- 统一全系统屏下三键（KEY1 / KEY2 / KEY3）交互规范：重构主循环按键状态机为“短按抬起提交、长按 500 ms 触发且不重复触发短按”；普通页面与子页统一短按 `KEY1` 返回 / `KEY2` 整屏 GC16 强刷 / `KEY3` 开关应用菜单，正文阅读态（图书阅读、网页正文、Agent 正文、内置阅读）统一短按 `KEY1` 上一页 / `KEY2` 整屏 GC16 强刷 / `KEY3` 下一页；任意页面及菜单内长按 500 ms 统一为 `KEY1` 直达桌面 / `KEY2` 整屏强刷 / `KEY3` 开关菜单。
  Unify physical key behavior across Pico OS: rework key dispatch in the event loop so short presses commit on release and 500 ms holds fire once without triggering short press; regular pages and subviews map short `KEY1` Back / `KEY2` full GC16 refresh / `KEY3` App Menu, active reading views (Books, Web Reader, Agent Inbox, Built-in Reading) map short `KEY1` Prev / `KEY2` full GC16 refresh / `KEY3` Next, and 500 ms holds globally map `KEY1` Home / `KEY2` full refresh / `KEY3` App Menu everywhere.
- 多页面交互与逻辑修复：修复传书页「管理已保存网络」未渲染正确视图及 STA 模式本地地址文字重叠；修复图书横屏阅读点击区间仍按竖屏宽度计算导致无法点中区开关工具条；修复 Agent 历史收件列表行距错位、点选条目无法退出列表及图片后无法翻阅历史文本的问题；为网页阅读断网态补齐「重新连接」按钮、正文页展示收藏/存书反馈并提示空收藏夹；设置页改为仅在 OTA 检查/下载期间保持唤醒并在离页时取消进行中的 OTA；专注时钟倒计时改为分钟对齐刷新并补齐休息结束提示音；菜单点选当前页关闭时统一走整屏 GC16 强刷。
  Multi-page logic & UX fixes: fix Transfer “Manage Saved Wi-Fi” rendering the home view and STA `.local` caption overlap; fix landscape tap zones in Books using portrait width so center taps toggle the toolbar properly; fix Agent history row hit-testing, item selection closing the list, and paging text history after images; add a Reconnect button when Web Reader is offline, show bookmark/save notices in article view, and show an empty-bookmarks notice; keep Settings awake only during active OTA and cancel OTA on exit; align Focus countdown redraws to minute boundaries with a break-end chime; use full GC16 when closing the menu onto the current page.

## v0.1.27 · 2026-11-22

- 根治 Wi-Fi/BLE 共存导致的联网与扫描失败：改为按需分时独占射频。进入传书、网页阅读、Agent 收件及启动 Wi-Fi OTA 前自动暂停 BLE，离开页面或 OTA 结束后自动恢复广播（不改写设置里的蓝牙开关）；BLE 收到 `transfer_start` / `webopen` / 切入联网页指令时先回包并延迟 120 ms 再切换，避免吞掉蓝牙响应；新增局域网 `POST /transfer/stop` 接口，便于 iOS 配套应用传书完成后远程退出传书页并恢复蓝牙重连。
  Root-fix Wi-Fi/BLE coexistence failures by time-sharing the radio on demand: pause BLE while Transfer, Web Reader, Agent Inbox or Wi-Fi OTA is active and resume automatically afterward without altering the Settings switch; defer BLE-triggered transitions to Wi-Fi pages by 120 ms so the OK notification flushes first; add LAN `POST /transfer/stop` so the iOS companion can end Transfer remotely and trigger automatic BLE reconnection.

## v0.1.26 · 2026-11-22

- 修复触屏配网“扫描失败”反复出现：扫描前自动暂停空闲 BLE 并在结束后恢复（已连接时共存失败再暂停重试一次）；扫描对瞬态 `ESP_ERR_WIFI_STATE`/超时重试、将结果取尽的 `ESP_FAIL` 视为结束、清理失败不再覆盖已成功的结果；失败提示附带错误码，串口日志输出失败阶段与内部堆余量；调大内部 DMA 预留并缩减 Wi-Fi 静态缓冲与 BLE 活动数以腾出内部内存。
  Fix repeated on-device Wi-Fi scan failures: pause idle BLE around scans (retry once with a pause when connected), retry transient `ESP_ERR_WIFI_STATE`/timeout, treat exhausted-list `ESP_FAIL` as end of results, keep successful results despite cleanup errors, show an error code on failure, log stage and internal heap on serial, and free internal RAM via a larger DMA reserve, fewer Wi-Fi static buffers and fewer BLE activities.

## v0.1.25 · 2026-11-22

- Wi-Fi OTA 检查与可靠性修复：当 `api.github.com` 限流（HTTP 403/429）或异常时，自动回退通过 `github.com/.../releases/latest` 302 跳转获取最新版本号并拉取 `.sha256` 校验文件；细化屏幕与串口错误原因（区分未配置 Wi-Fi、超时、限流、HTTP 状态与连接错误）；修复重定向上下文 `rctx` 在 HTTPS 读取完成前被释放的生命周期隐患；OTA 联网期间由主循环自动暂停 BLE 并在结束后恢复，避免无线电与内存竞争。
  Wi-Fi OTA check & reliability fixes: automatically fall back to the `github.com/.../releases/latest` 302 redirect plus `.sha256` checksum download when `api.github.com` is rate-limited (HTTP 403/429) or fails; surface specific on-screen and serial error causes (missing Wi-Fi, timeout, rate limit, HTTP status, connect failure); fix redirect context `rctx` lifetime so it outlives the active HTTPS client; pause BLE on the main loop during active OTA checks/downloads and resume automatically afterward.
- 传书双存储入参修复：解除 `read_pico_transfer_start()` 对 `is_flash = true` 与 `font_dir` / `sd_root` 并存的拒绝，确保挂载 TF 卡同时切换图书上传至内置 Flash 时传书服务正常启动；同时修正该模式下 TF 字体上传改按 TF 卡可用空间校验。
  Transfer dual-storage fix: allow `read_pico_transfer_start()` to accept `is_flash = true` together with mounted TF card `font_dir` and `sd_root`, and check TF card free space when uploading fonts while book uploads target internal Flash.

## v0.1.24 · 2026-11-22

- 轻量蓝牙控制通道（BLE / NimBLE）：新增独立 `read_pico_ble` 组件与 `ble_service` 桥接层（仅外设单连接、PSRAM 缓冲、Wi-Fi/BLE 软件共存），面向 iOS CoreBluetooth 配套应用提供 `ReadPico-XXXX` 广播与状态信标、标准 DIS (`0x180A`) / BAS (`0x180F`) 以及自定义控制 GATT 服务（支持单包裸 JSON 与 4 KB 分包重组）。
  Lightweight BLE companion channel (NimBLE): add standalone `read_pico_ble` component and `ble_service` bridge (peripheral-only single link, PSRAM allocation, Wi-Fi/BLE software coexistence) exposing `ReadPico-XXXX` advertising/status beacon, standard DIS (`0x180A`) / BAS (`0x180F`), and custom companion GATT service with raw JSON and 4 KB chunked framing for iOS CoreBluetooth apps.
- iOS 蓝牙与局域网配套能力闭环：支持经 BLE 可选 6 位配对码鉴权（`auth_verify`，含防爆破冷却与断连重置）、免切热点扫描/保存/遗忘最多 5 组 Wi-Fi、远程拉起/停止局域网传书并异步推送 IP/URL 切换事件、无 Wi-Fi 一键对时与时区同步、设备设置读写（`ble_enabled`/`ble_pin_required`，严禁 VCOM/PMIC 写操作）、离线配置 Agent（MQTT）与定时看板、远程打开网页/切换应用/强刷/锁屏、看板查询以及短文本/看板备忘直传；统一 BLE 与局域网 `device_id`（基础 MAC）与 `ble_name`（含 mDNS TXT `id`/`ble`），解耦内置存储模式下 TF 卡锁屏图/便签/字体/看板访问，`POST /webopen` 在传书页自动跳入网页阅读，`POST /webclip` 新增 JSON 剪藏；「设置 → 网络与时间」提供蓝牙与配对码独立开关，详见 `docs/BLE_PROTOCOL.md` 与 `docs/HTTP_API.md`。
  iOS BLE & LAN companion polish: add optional 6-digit BLE PIN auth (`auth_verify` with rate-limiting and disconnect reset), hotspot-free Wi-Fi scan/save/forget (up to 5 networks), remote LAN transfer start/stop with async IP/URL handoff notifications, offline time/timezone sync, device settings read/patch (`ble_enabled`/`ble_pin_required`, never VCOM/PMIC writes), offline Agent/Ambient configuration, remote `webopen`/`open_app`/`refresh_screen`/`lock`, dashboard stats query, and direct short-text/dashboard memos; unify `device_id` (base MAC) and `ble_name` across BLE, `GET /info` and mDNS TXT (`id`/`ble`); decouple mounted TF card screensaver/sketches/fonts/dashboard endpoints from internal-flash book upload mode; auto-route `POST /webopen` from Transfer to Web Reader and accept JSON on `POST /webclip`; expose BLE and BLE-PIN toggles in Settings → Network & Time (see `docs/BLE_PROTOCOL.md` and `docs/HTTP_API.md`).

- 书架双向同步、网页收藏与专注时钟伴侣接口：HTTP `GET /books` 附带逐书阅读进度（`has_progress`/`percent`/`chapter`/`byte_off`/`order`）并支持 `?download=1` 原文件流式下载；`/notes` 新增 `GET ?format=json` 结构化书签/摘录列表与 `DELETE` 按条/清空删除；抽取公共 `web_bookmarks` 模块并在 HTTP（`/webmarks`）与 BLE（`webmarks_get/add/del`）开放最多 20 条网页收藏同步；HTTP（`/focus`）与 BLE（`focus_get/start/stop`）开放专注时钟状态查询与前台番茄钟远程启停；BLE 更新看板文字时在「我的看板」页即时重载刷新。
  Bookshelf sync, web bookmarks & focus companion APIs: enrich HTTP `GET /books` with per-book reading progress (`has_progress`/`percent`/`chapter`/`byte_off`/`order`) and `?download=1` file streaming; add structured JSON notes (`GET /notes?format=json`) and per-item/full deletion (`DELETE /notes`); extract shared `web_bookmarks` storage exposed over HTTP (`/webmarks`) and BLE (`webmarks_get/add/del`); expose Focus Pomodoro status and foreground remote start/stop over HTTP (`/focus`) and BLE (`focus_get/start/stop`); reload Personal Dashboard immediately when BLE updates `/sdcard/dashboard.txt`.

## v0.1.22 · 2026-11-21

- OTA 升级可靠性修复：Wi-Fi OTA 与局域网 `PUT /ota` 改用 `OTA_WITH_SEQUENTIAL_WRITES` 按扇区按需擦除，消除已建连下载前的整片擦除阻塞；GitHub Releases 跨主机 302 重定向改为捕获 `Location` 后重建干净 HTTPS 客户端并扩大收发缓冲（`16 KB / 4 KB`）；补齐完整流接收校验、有界超时重试、分阶段中文错误提示与详细错误日志。
  OTA reliability fixes: switch Wi-Fi OTA and LAN `PUT /ota` to `OTA_WITH_SEQUENTIAL_WRITES` to eliminate full-partition erase stalls on active HTTP streams; rebuild a clean HTTPS client with larger buffers (`16 KB / 4 KB`) across GitHub Releases cross-host 302 redirects; add complete-stream verification, bounded `EAGAIN` retries, stage-specific status messages, and error logging.

## v0.1.21 · 2026-11-21

- 配套客户端局域网接口（`api_version: 2`）：扩充 `GET /info`（固件版本、双存储余量、能力开关与缓存电池状态），新增锁屏图片管理（`GET/PUT/DELETE /screensaver`）、手写便签同步（`GET/DELETE /sketches`）、设备设置读写（`GET/PATCH /settings`）、空闲切换上传存储目标（`POST /storage`）、手机一键对时与时区同步（`GET/POST /time`）、字体列举/删除/切换（`GET/DELETE/POST /fonts`）以及个人看板文字与阅读统计（`GET/PUT/DELETE /dashboard`）。
  Companion LAN APIs (`api_version: 2`): expand `GET /info` (firmware version, dual-storage capacity, capability flags and cached battery status), and add lock-screen image management (`GET/PUT/DELETE /screensaver`), sketch sync (`GET/DELETE /sketches`), device settings (`GET/PATCH /settings`), idle storage switching (`POST /storage`), phone time/timezone sync (`GET/POST /time`), font listing/deletion/selection (`GET/DELETE/POST /fonts`), and dashboard note/reading stats (`GET/PUT/DELETE /dashboard`).
- 局域网安全、发现与 OTA 增强：mDNS `_http._tcp` 广播 `device` / `api` / `ver` / `mac` / `pin` TXT 记录；传书页展示会话 6 位随机配对码并新增可选强制鉴权开关（`POST /auth/verify` 与 `X-Pico-Pin` 校验）；`PUT /ota` 支持可选 `X-Pico-SHA256` 端到端校验、屏幕实时进度展示并消除 HTTPD 线程 I2C 竞争。
  LAN security, discovery & OTA improvements: publish `device` / `api` / `ver` / `mac` / `pin` mDNS TXT records; show a 6-digit session PIN on the Transfer page with optional enforcement (`POST /auth/verify` and `X-Pico-Pin`); add optional `X-Pico-SHA256` verification, live on-screen progress, and race-free cached PMU battery checks to `PUT /ota`.
- 发布产物补全：发布流水线现同步上传 `pico-os-merged.bin`、`pico-os-app.bin` 与 `pico-os-app.bin.sha256`，同时支持浏览器 USB 刷机与 Wi-Fi / 局域网 OTA 升级。
  Release artifacts: publish `pico-os-app.bin` and `pico-os-app.bin.sha256` alongside `pico-os-merged.bin` so both browser USB flashing and Wi-Fi / LAN OTA updates work out of the box.

## v0.1.20 · 2026-11-21

- 桌面与应用菜单：将“小纸 Pico 宫格桌面”加入一级菜单首位，并在应用菜单底栏新增“回桌面”按钮，可从任意页直接返回开机宫格首页。
  Launcher & App Menu: add the Pico OS grid home to the top of the root app menu and add a Home button to the menu bottom bar so any page can return directly to the boot grid.
- 随手便签：修复触控坐标未旋转导致的落点偏移与无法拖动书写问题，改用连续 DU 实现跟手滑动输入与笔画插值，修正竖屏 PNG 导出方向并补齐带边框工具栏与状态反馈。
  Sketch: fix unrotated touch coordinate offset and tap-only input by tracking continuous drags with continuous DU and stroke interpolation, exporting upright portrait PNGs, and adding bordered toolbar controls with status feedback.
- 固件版本识别：移除 `sdkconfig.defaults` / `sdkconfig.ci` 中写死的 `CONFIG_APP_PROJECT_VER="v0.0.0"`，并在 `CMakeLists.txt` 中于标签构建时自动采用 `GITHUB_REF_NAME`（本地回退 `git describe`），使概览页与 Wi-Fi OTA 正确识别固件版本。
  Firmware version: remove hardcoded `CONFIG_APP_PROJECT_VER="v0.0.0"` from `sdkconfig.defaults` and `sdkconfig.ci`, and read `GITHUB_REF_NAME` in `CMakeLists.txt` on tagged CI builds (falling back to `git describe` locally) so Overview and Wi-Fi OTA report the actual version.
- 统一时钟与手动调时：开机从 PMU RTC 恢复主机时钟，专注时钟与我的看板共用同一时间源；新增通用年月日时分与时区手动校准界面，可在专注时钟、我的看板与设置页快速进入并同步写入主板 RTC。
  Unified clock & manual time setup: restore the host clock from the PMU RTC at boot so Focus Clock and Dashboard share one time source, and add a shared date/time/timezone editor accessible from Focus Clock, Dashboard and Settings that persists to the PMU RTC.
- 设置应用：修复手势按下返回整页刷新导致主循环立即取消点击手势的缺陷（改为局部 DU 按下态），并为网络与时间、显示与阅读、睡眠与屏保、电源与提示、设备与系统工具、系统更新提供独立子页。
  Settings: fix gesture press returning full-page redraws that cancelled taps before release (switched to local DU press feedback), and provide dedicated sub-pages for Network & Time, Display & Reading, Sleep & Saver, Power & Alerts, Device & Tools, and System Update.

## v0.1.18 · 2026-11-21

- 设置与个人看板：修复“设置”页选项点击后仅高亮无法进入或调整的问题（改用抬手手势提交），修正三等分触控区间与计划唤醒时区显示；修复个人看板与定时看板按钮越界/重叠。
  Settings & Dashboard: fix Settings rows highlighting without activating by migrating to release-to-commit gestures, fix 3-way row split and timezone display, and fix Dashboard / Scheduled Dashboard button bounds and overlap.
- 设备自检与 PMU：改为同主版本下限语义版本校验，兼容 `1.1.0` 及以上同主版本 PMU 固件。
  Self-test & PMU: use same-major lower-bound semver checks so PMU firmware `1.1.0` and newer `1.x` versions are accepted.
- 联网、OTA 与底层修复：补齐网页阅读与 GitHub OTA 的 3xx 重定向跟随与超时重试，迁移 OTA SHA-256 至 ESP-IDF v6.1 PSA Crypto API；修复锁屏图重复解码、专注/便签/订阅页清屏与菜单把手、定时看板时区与 SNTP 停网并发竞态。
  Networking, OTA & Core fixes: follow 3xx redirects and retry `EAGAIN` in Web Reader and GitHub OTA, migrate OTA SHA-256 to ESP-IDF v6.1 PSA Crypto API, remove double decoding for saver images, restore page clear/menu handle on Focus/Sketch/Feeds, fix scheduled dashboard timezone, and guard SNTP teardown.

## v0.1.17 · 2026-11-21

- 图书：书架、传书网页与删除接口支持 `.md` 和 `.cbz`。Markdown 标题可按章节导航，清理常见行内标记；CBZ 图片按自然文件名排序，并以每 20 页分组。
  Books: add `.md` and `.cbz` to the shelf, transfer page and deletion API. Markdown headings provide chapter navigation with common inline markers cleaned; CBZ images sort naturally and group into chapters of twenty pages.
- 新增随手便签，可用三档笔粗和橡皮绘制、撤销、清空，导出灰度 PNG 或设为图片锁屏。
  Add Sketch with three brush sizes, eraser, undo, clear, grayscale PNG export and image lock-screen selection.
- 新增桌面时钟与番茄钟，支持 15/25/45 分钟专注、5 分钟休息、静音提示与 NVS 完成计数。
  Add a desk clock and pomodoro timer with 15/25/45-minute focus sessions, 5-minute breaks, mute-aware alerts and an NVS completion count.
- 定时看板：新增独立 `rp_ambient` NVS 配置，可选 15/30/60/120/360/720/1440 分钟刷新周期、小时级免打扰时段，以及 HTTP JSON、HTTP 图片或本地看板来源。深睡前按配置设置 PMU 单次闹钟；`wake_reason == 6` 时在自检续跑与 VCOM 标定之外执行刷新、GC16 推屏并重新设置下一次闹钟。局域网传书页新增配置表单，鉴权头不回显。
  Scheduled dashboard: add separate `rp_ambient` NVS settings for 15/30/60/120/360/720/1440-minute intervals, hourly quiet periods, and HTTP JSON, HTTP image or local dashboard sources. Deep sleep arms a one-shot PMU alarm; `wake_reason == 6` refreshes and presents with GC16 outside self-test resume and VCOM setup, then arms the next alarm. The local transfer page configures it without echoing the authorization header.
- HTTP 看板规范：JSON 卡片接受可选字符串 `title`、`subtitle`、`body`、`footer`（单字段最多 512 字节）；图片为 HTTP(S) PNG/JPEG，下载上限 2 MiB。可设置请求 `Authorization` 头；仅接收 2xx 响应，联网和读取共用 25 秒超时预算。
  HTTP dashboard format: JSON cards accept optional string fields `title`, `subtitle`, `body` and `footer` (up to 512 bytes each); images are HTTP(S) PNG/JPEG with a 2 MiB download cap. An `Authorization` request header can be configured; only 2xx responses are accepted, within a shared 25-second network and fetch budget.
- PMU：新增 `read_pico_pmu_time_sync()`、`read_pico_pmu_alarm_set()` 与 `read_pico_pmu_alarm_get()`，封装小端载荷，并按协议检查闹钟模式与秒数范围。
  PMU: add `read_pico_pmu_time_sync()`, `read_pico_pmu_alarm_set()` and `read_pico_pmu_alarm_get()` helpers for little-endian payloads and protocol-defined alarm mode and seconds bounds.
- Agent：消息格式为 `{"type":"text","title":"标题","text":"正文","id":"msg_123","actions":["已读","批准"],"sound":true}`，或 `{"type":"image","url":"https://…","id":"msg_124","actions":["已读"],"sound":true}`。`id` 最多 64 字节，最多 4 个动作标签、每项最多 24 字节。设备保留最近 20 条消息；动作回执发到 `<topic>/reply`，QoS 1，JSON 字段为 `id`、`action`、`ts`。提示音最长 175 ms，遵循全局静音并延后到页面推屏后播放。
  Agent: messages use `{"type":"text","title":"title","text":"body","id":"msg_123","actions":["Read","Approve"],"sound":true}` or `{"type":"image","url":"https://…","id":"msg_124","actions":["Read"],"sound":true}`. `id` is limited to 64 bytes, with up to four action labels of 24 bytes each. The device retains its latest 20 messages. Replies publish QoS 1 JSON fields `id`, `action` and `ts` to `<topic>/reply`. The soft cue lasts at most 175 ms, follows global mute and runs after page presentation.

## v0.1.16 · 2026-11-21

- 网络：Wi-Fi 凭据迁移到 v2，兼容旧版单网络并支持最多五组；STA 扫描已保存网络并优先连接信号最强者。传书网页和设备页可查看、添加、覆盖或遗忘网络；STA 服务提供 `http://readpico.local` 与 HTTP mDNS 广播。
  Networking: migrate Wi-Fi credentials to v2 with v1 single-network compatibility and up to five saved networks; scan and prefer the strongest saved AP. Manage networks from the transfer webpage or device, and advertise the STA service at `http://readpico.local` over mDNS.
- 设置与电源：新增一级“设置 Settings”入口，集中提供网络与时区、阅读显示、睡眠屏保、充电指示灯、低电提醒和全局静音设置；启动时同步 PMU 电源配置，阅读中低电时保存进度并提示。
  Settings and power: add a root Settings page for network/timezone, reader display, sleep/saver, charge LED, low-battery alerts and global mute; sync PMU settings at boot and save progress with a low-battery prompt while reading.
- 网页阅读：支持最多 20 条 NVS 收藏、直接存到书架，以及手机通过 `/webopen` 推送 HTTP(S) 地址后在设备自动打开。
  Web reading: add up to 20 NVS bookmarks, save extracted pages to the shelf, and open HTTP(S) URLs pushed from a phone through `/webopen`.

## v0.1.15 · 2026-11-21

- 阅读刷新：新增纯净/均衡/极速三档，支持每页 GC16、GL16 定稿和 DU 及周期性 GC16 清残影；工具栏保留强刷和长按 KEY2 手动清残影。
  Reader refresh: add clean, balanced and fast profiles with per-page GC16, GL16 or DU and periodic GC16 cleanup; keep toolbar full refresh and long KEY2 ghost clearing.
- 排版：英文整词优先折行、中文标点避头尾；新增可持久化行距、边距和可变字体字重调节。
  Typography: keep English words together when possible and apply Chinese kinsoku; add persistent line spacing, margins and variable-font weight controls.
- 阅读方向与手势：支持竖屏、横屏和稳定 1.5 秒的自动旋转，以及关闭、晃动和轻敲翻页；阅读页退出时恢复屏幕和传感器默认状态。
  Reading orientation and gestures: support portrait, landscape and auto-rotation after 1.5 seconds of stability, plus off, shake and tap page turning; restore display and sensor defaults when leaving the reader.
- 笔记与搜索：书签和摘录可导出 UTF-8 Markdown；传书网页可下载有笔记图书的 Markdown；支持当前章节搜索并跳转到匹配位置。
  Notes and search: export bookmarks and excerpts as UTF-8 Markdown, download note files for books with notes on the transfer page, and search the loaded chapter with direct result navigation.

## v0.1.14 · 2026-11-21

- 看板：增加“继续阅读”直达书架和 PMU 设备时间同步操作；概览页明确标注当前固件版本。
  Dashboard: add a direct Continue Reading entry to the shelf and a PMU clock-sync action; label the current firmware version clearly on Overview.
- 字体：把字体管理加入一级应用菜单，方便查找和切换 TF 卡字体。
  Fonts: add Font Management to the root app menu so SD-card fonts are easier to find and switch.
- 自检：身份检查失败时显示 PMU 读取错误、设备 ID、协议版本或固件版本原因；后续依赖步骤仍显示跳过。
  Self-test: report PMU read, device ID, protocol version or firmware version details for identity failures; dependent checks remain skipped.
- 书架、看板与桌面：恢复开机六格桌面，修正阅读页字体入口；看板可继续阅读、显示 UTC+8，并在 STA 联网后校准 PMU 时钟。
  Shelf, dashboard and launcher: restore the six-tile default home, fix the font page route, add Continue Reading, show UTC+8 and sync the PMU clock after STA connects.
- 网络阅读与网页剪藏：下载可取消并在退出前完成回收；网页解析容忍常见不规范标记，剪藏折叠 CRLF 并清理控制字符。
  Web reading and clipping: downloads cancel and join before network teardown; parsing tolerates malformed markup, and clipping folds CRLF and cleans control characters.
- Agent 与笔记：Agent 配置存入独立 NVS 并支持运行中热更新；图书笔记列表、系统工具导航与安装弹窗翻译修正。
  Agent and notes: store Agent configuration in dedicated NVS with live updates; fix note list layout, system-tool navigation and installer-dialog localization.

## 2026-11-20

- 本地内容可靠性：内置存储仅在检测到分区全擦除时自动初始化；已有内容遇到挂载错误时保留数据并报告不可用。TF 卡和内置存储同时可用时，可在传书页点按容量行切换图书上传目标，切换仅在上传空闲时重启服务；字体仍只上传至 TF 卡。Wi-Fi 覆盖遇到已提交文件留下的过期备份时可继续替换；字体配置仅在字体成功加载后更新。
  Local content reliability: auto-initialize internal storage only when the partition is erased; preserve existing data on mount errors. When TF and internal storage are both available, tap the capacity row to switch the book upload target; switching restarts the service only while idle, and fonts remain TF-only. Wi-Fi replacement can proceed past stale backups left beside committed files, and font settings update only after a successful font load.
- 阅读体验：底部进度条现在可直接点按跳转；跨章节跳转会继续分页到目标位置，避免落到只预排的前几页。
  Reading: tap the bottom progress track to seek directly. Cross-chapter seeking paginates through the target offset instead of stopping at the first pre-rendered pages.
- 书架与阅读：增加按图书保存的书签和整页摘录，笔记迁至图书目录旁的隐藏文件，不限制条目数或摘录长度，实际受存储空间和内存限制。旧固件 NVS 笔记会在首次打开时迁移。清阅读进度保留笔记，删除或替换图书时清理笔记。
  Bookshelf and reading: add per-book bookmarks and full-page excerpts in hidden sidecar files, with no item-count or excerpt-length cap beyond available storage and memory. Legacy NVS notes migrate on first open. Clearing resume progress preserves notes; deleting or replacing a book removes them.
- 续读：只有路径和文件大小都匹配的有效进度才显示续读确认；已删除或被替换的文件不会留下误导性的续读提示。
  Resume: show the confirmation only when path and file size match a valid progress record; missing or replaced files no longer leave a misleading prompt.
- 新增网页阅读：在设备输入 HTTP/HTTPS 地址，最多抓取 512 KiB 并按图书布局分页；同一 WiFi 下可用浏览器书签将网页正文剪藏到当前书架。静态提取不运行网页脚本、不加载 CSS 或图片，离开页面或设备锁屏后停止联网服务。
  Add Web Reader: enter an HTTP/HTTPS address on the device, fetch up to 512 KiB and paginate with the book layout. A browser bookmark on the same WiFi can clip page text into the current shelf. Extraction is static, with no scripts, CSS or images; networking stops when leaving the page or locking the device.
- 新增 Agent 收件：从应用菜单打开后，使用本机传书页配置的 MQTT/TLS Broker 与主题接收 JSON 文字或 HTTPS 图片；文字可分页阅读，图片保存至 TF 卡并设为锁屏屏保。仅在页面活动且设备已连接 WiFi 时联网；图片大小上限 2 MiB，屏保文件为 `agent_screensaver.jpg/png`。
  Add Agent Inbox: open it from the app menu and receive JSON text or HTTPS images through the MQTT/TLS broker and topic configured on the local transfer page. Text is paginated; images are saved to TF and selected as the lock-screen saver. Networking runs only while the page is active and WiFi is connected; images are capped at 2 MiB and stored as `agent_screensaver.jpg/png`.
- Pico OS 桌面改为六格布局，网页阅读、我的看板等日常应用可直接进入，同时保留原有离线入口与应用菜单。
  Expand the Pico OS launcher to six tiles for direct access to Web Reader, Dashboard and other daily apps while retaining offline navigation and the full app menu.
- 睡眠设置增加无操作自动睡眠时间：默认 2 分钟，可选 30 秒至 60 分钟或关闭；自动锁屏继续使用已选的浅睡、深睡或关机模式。
  Add an adjustable idle timeout before automatic sleep: 2 minutes by default, with options from 30 seconds to 60 minutes or off. Automatic lock continues to use the selected light, deep or power-off mode.
- 修复首页看板和系统工具新增中文缺少内置字形的问题；重新生成内置字体子集。
  Add the missing built-in glyphs for the new dashboard and System Tools Chinese text by regenerating the embedded font subset.
- 修正设备自检的失败级联：PMU 未就绪或探活前置项失败时，未运行步骤显示“跳过”；修正探活/命令分组边界并显示跳过计数。
  Prevent self-test failure cascades: show unexecuted checks as skipped when the PMU or a prerequisite probe fails, correct the probe/command grouping and include skipped counts.
- Pico OS 一级菜单现在突出图书、传书、看板、设备状态和自检；刷新、传感器、存储等开发诊断统一收进“系统工具”，不再把 Pico OS 桌面与硬件演示页并列呈现。
  The Pico OS root menu now foregrounds books, transfer, dashboard, device status and self-test. Refresh, sensor, storage and other development diagnostics are grouped under System Tools instead of appearing beside the launcher as peer demo pages.
- 锁屏默认改为 PMU 软睡眠，短按侧边电源键即可开机；显式关机档仍需长按开机。图书每次翻页及应用/菜单切换使用整屏 GC16，减少上一页残影。
  Default lock now uses PMU soft sleep, so a short power-key press boots the device; explicit power-off still requires a long press. Book turns and app/menu transitions use full-screen GC16 to reduce prior-page ghosting.
- 修正浏览器刷机页的连接排查说明，移除 Read Pico 上不存在的 BOOT 键操作。
  Correct the browser flashing connection guidance; Read Pico has no physical BOOT button.

## 2026-11-16 · Pico OS

- 新增 Pico OS 桌面入口与第一阶段产品/视觉基线；保留原厂硬件驱动、图书、传输及诊断页面。
  Add the Pico OS launcher and Phase 1 product/visual baseline while retaining factory drivers, books, transfer and diagnostics.

按日期和作者简述对用户可见的功能变化；详细实现历史见 Git。使用方法见 [README](../README.zh-CN.md)。
User-visible changes by date and author; Git retains implementation history. See [README](../README.md) for usage.

## 2026-11-21

- 固件：16 MB Flash 改为双 4 MB OTA 槽，内置图书存储扩至 7 MB；启用启动回滚保护。首次迁移需通过 Web Flasher 擦除并整机刷写，之后可在设置中使用 Wi-Fi OTA，也支持传书网页上传固件。
  Firmware: use dual 4 MB OTA slots and expand internal book storage to 7 MB, with boot rollback protection. The first migration requires an erase and full Web Flasher install; later updates support Wi-Fi OTA in Settings or firmware upload from the transfer page.

## 2026-10-09

- 锁屏：未单独选择时默认关机（EN=0，长按约 1 秒开机）。已保存的浅睡或深睡不变。
  Power-key lock defaults to power-off when no mode is stored. A saved light or deep choice stays.
- 空闲 2 分钟自动锁屏，睡眠档仍按已选的浅睡、深睡或关机。传书页停留期间不计时。
  Lock after 2 minutes idle, using the saved light, deep, or power-off mode. The transfer page does not count idle time.

## 2026-09-28 · UNSaWEN

- 阅读：进入书架先确认是否续读；ZIP目录连续读取、字宽测量不生成位图，当前章先排起始/续读页，其余分页分批补齐。
  Confirm resume before opening the last book; read ZIP directories sequentially, measure advances without rasterizing, and paginate the initial/resume pages before completing the chapter incrementally.
- EPUB插图：默认占位，点击后单独预览本地JPEG/PNG，返回保持正文位置；标题前的章首图片及同资源单独标为标题图，其他重复图片提示本次已读章节中最早出现的位置，开章不再反复解码重复图片。
  Show image placeholders and load local JPEG/PNG previews only on tap, returning to the same text position; label opening title images and matching resources separately, retaining earliest-visited hints for other repeated illustrations and avoid decoding images on chapter opening.
- 手势：滑动翻页阈值由120缩短到64像素，保留抬手提交、轻点容差和短拖取消。
  Reduce swipe distance from 120 to 64 pixels while retaining release-to-commit, tap tolerance and short-drag cancellation.
- EPUB：ZIP 条目、资源项及章节上限提高到 32768，使用固定窗口扫描ZIP目录和紧凑索引查找，标题按实际长度保存，OPF/导航上限4 MiB；打开和排版显示等待提示，失败显示具体原因。
  Raise EPUB ZIP, manifest and spine limits to 32768, scan ZIP directories through a fixed window, use compact indexed lookup and actual-length titles, and allow 4 MiB OPF/navigation metadata; show parsing/layout wait hints and failure reasons.
- WiFi：TF 卡支持上传完整 TTF 字体，32 MiB 上限、同名确认、提交前结构校验及中断恢复；传书期间暂停卡上字体读取，离页恢复。
  Upload complete TTF fonts to TF over WiFi with a 32 MiB limit, confirmed replacement, pre-commit structural checks and interruption recovery; suspend card font reads during transfer and resume on exit.
- 部署：随仓库提供未修改的 ChillDuanSans VF v1.30、原 OFL-1.1 许可和来源校验；内置子集命名为 Read Pico UI，保留原版权与许可。
  Bundle unmodified ChillDuanSans VF v1.30, original OFL-1.1 terms and source verification; name the embedded subset Read Pico UI and retain attribution and licensing.

## 2026-09-27 · UNSaWEN

- EPUB 图片位置增加“[图片]”占位，避免纯图片章节显示为空白；暂不解码图片。
  Show “[图片]” placeholders at EPUB image positions so image-only chapters are visible; image decoding is not yet supported.

- 修复长篇 EPUB 因条目或章节超过 512 而无法打开的问题；上限提高到 2048，单资源解压上限仍为 2 MiB。
  Fix long EPUBs failing to open above 512 entries or chapters; raise the limit to 2048 while retaining the 2 MiB uncompressed resource limit.

- 图书阅读：支持 TF 卡或内置存储的 UTF-8/GBK TXT 与纯文本 EPUB，目录、逐书续读、字号、手势翻页及默认关闭的实验晃动翻页。
  Read UTF-8/GBK TXT and text-only EPUB from TF or internal storage, with a TOC, per-book resume, font sizes, gestures and optional experimental shake-to-turn.
- 图书管理：增加拼音/首字母/英文搜索、来源筛选、名称/最近阅读排序、详情，以及分别确认的单本/批量删除和清进度。
  Add pinyin/initials/English search, source filters, name/recent sorting, details and separately confirmed single/batch deletion or progress reset.
- WiFi 传书：支持设备热点和已有网络、触屏/网页配网、连接与网址二维码；网页管理当前存储，支持确认替换、取消和重试；停止后返回进入前的位置。
  Transfer over the device hotspot or an existing network, with touchscreen/web provisioning and connection/URL QR codes. Manage current storage in the browser, confirm replacements, cancel or retry uploads, and return to the entry location on stop.
- 可靠性：处理保存失败与部分成功重试、中文文件名和覆盖中断恢复；修复显示欠载后相位队列残留导致的死锁；检测 TF 失效后停止相关消费者并回退字体，插回后需显式重挂。
  Handle save failures, partial-operation retries, Chinese filenames and interrupted replacements. Fix a display queue deadlock after underrun; stop affected consumers and fall back fonts on TF loss, requiring explicit remount after reinsertion.
