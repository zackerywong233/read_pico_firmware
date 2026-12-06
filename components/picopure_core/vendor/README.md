# stb_image

`stb_image.h` v2.30 is an unmodified upstream file from
[nothings/stb](https://github.com/nothings/stb/blob/master/stb_image.h).
Its MIT/public-domain dual-license notice is retained at the end of the header.
`book_image.c` enables JPEG/PNG only and supplies a bounded PSRAM allocator.

`stb_image.h` v2.30 为未修改的上游文件，文件末尾保留 MIT/公共领域双许可声明。
`book_image.c` 仅启用 JPEG/PNG，并提供有总量限制的 PSRAM 分配器。

`tjpgd.c` and `tjpgd.h` are TJpgDec R0.03 sources from
[Espressif esp_jpeg](https://github.com/espressif/idf-extra-components/tree/master/esp_jpeg/tjpgd)
with a 2-line local saturation fix (`BYTECLIP`) in the `JD_FORMAT == 2` grayscale
output path (`mcu_output`) so `JD_FASTDECODE == 1` IDCT/DC overshoots saturate cleanly
instead of wrapping around. ChaN's original redistribution notice is retained in `tjpgd.c`.
`tjpgdcnf.h` is the local configuration: native Y-only grayscale output (`JD_FORMAT=2`),
scaling enabled, 1024-byte input buffer (covering combined DHT/DQT segments),
optimization level 1, no default Huffman tables.

`tjpgd.c` 与 `tjpgd.h` 来自 Espressif esp_jpeg 的 TJpgDec R0.03 源码并保留 ChaN 原声明，
仅在 `mcu_output` 的 `JD_FORMAT == 2` 灰度输出分支补充两处 `BYTECLIP` 饱和限幅，
防止 `JD_FASTDECODE == 1` 下 IDCT/DC 过冲发生 8 位无符号回绕噪点。
`tjpgdcnf.h` 是本地配置：原生 Y 灰度直出（`JD_FORMAT=2`）、启用缩小、1024 字节输入缓冲（兼容合并 DHT/DQT 段）、一级优化、不补缺失的霍夫曼表。
