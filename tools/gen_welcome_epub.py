#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Generate assets/welcome_guide.epub (《墨简·上手手札》 3-chapter interactive micro-book)."""

from __future__ import annotations

import struct
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "assets" / "welcome_guide.epub"


def make_guide_diagram_png(w: int = 440, h: int = 180) -> bytes:
    """Create a crisp 8-bit grayscale PNG diagram illustrating Read Pico zones and keys."""
    buf = bytearray([248] * (w * h))

    def px(x: int, y: int, val: int) -> None:
        if 0 <= x < w and 0 <= y < h:
            buf[y * w + x] = val

    def rect(x0: int, y0: int, rw: int, rh: int, val: int, thickness: int = 2) -> None:
        for t in range(thickness):
            for x in range(x0 + t, x0 + rw - t):
                px(x, y0 + t, val)
                px(x, y0 + rh - 1 - t, val)
            for y in range(y0 + t, y0 + rh - t):
                px(x0 + t, y, val)
                px(x0 + rw - 1 - t, y, val)

    def fill_rect(x0: int, y0: int, rw: int, rh: int, val: int) -> None:
        for y in range(y0, y0 + rh):
            for x in range(x0, x0 + rw):
                px(x, y, val)

    # Outer border
    rect(4, 4, w - 8, h - 8, 24, 2)
    # Device screen box in center
    sx, sy, sw, sh = 90, 16, 260, 122
    fill_rect(sx, sy, sw, sh, 255)
    rect(sx, sy, sw, sh, 16, 2)
    # Dashed vertical touch zone splits (25% / 50% / 25%)
    z1 = sx + sw // 4
    z2 = sx + (sw * 3) // 4
    for y in range(sy + 6, sy + sh - 6, 6):
        for dy in range(3):
            px(z1, y + dy, 96)
            px(z2, y + dy, 96)
    # Center focus highlight
    fill_rect(z1 + 10, sy + 24, (z2 - z1) - 20, sh - 48, 232)
    rect(z1 + 10, sy + 24, (z2 - z1) - 20, sh - 48, 64, 1)
    # Right-side physical power button
    fill_rect(sx + sw, sy + 46, 10, 30, 20)
    # Three chin keys below screen
    kw = 74
    gap = 19
    for idx in range(3):
        kx = sx + idx * (kw + gap)
        fill_rect(kx, sy + sh + 8, kw, 22, 220 if idx != 1 else 36)
        rect(kx, sy + sh + 8, kw, 22, 20, 1)
    # Decorative mountain/wave strokes on left & right margins for grayscale dithering showcase
    for x in range(16, 78):
        for y in range(30, 150):
            shade = 170 + ((x * 3 + y * 2) % 68)
            if y > 90 + int(18 * ((x % 23) / 23.0)):
                px(x, y, shade - 50)
    for x in range(364, 424):
        for y in range(30, 150):
            if (x + y) % 5 == 0:
                px(x, y, 120)

    raw_rows = bytearray()
    for y in range(h):
        raw_rows.append(0)
        raw_rows.extend(buf[y * w : (y + 1) * w])

    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)
    idat = zlib.compress(bytes(raw_rows), 9)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


CONTAINER_XML = """<?xml version="1.0" encoding="UTF-8"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
  <rootfiles>
    <rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/>
  </rootfiles>
</container>
"""

CONTENT_OPF = """<?xml version="1.0" encoding="UTF-8"?>
<package xmlns="http://www.idpf.org/2007/opf" unique-identifier="BookId" version="2.0">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:title>墨简·上手手札</dc:title>
    <dc:creator>PicoPure</dc:creator>
    <dc:language>zh-CN</dc:language>
    <dc:identifier id="BookId">urn:uuid:picopure-welcome-guide-v1</dc:identifier>
  </metadata>
  <manifest>
    <item id="ncx" href="toc.ncx" media-type="application/x-dtbncx+xml"/>
    <item id="ch1" href="ch1.xhtml" media-type="application/xhtml+xml"/>
    <item id="ch2" href="ch2.xhtml" media-type="application/xhtml+xml"/>
    <item id="ch3" href="ch3.xhtml" media-type="application/xhtml+xml"/>
    <item id="img_map" href="images/guide_map.png" media-type="image/png"/>
  </manifest>
  <spine toc="ncx">
    <itemref idref="ch1"/>
    <itemref idref="ch2"/>
    <itemref idref="ch3"/>
  </spine>
</package>
"""

TOC_NCX = """<?xml version="1.0" encoding="UTF-8"?>
<ncx xmlns="http://www.daisy.org/z3986/2005/ncx/" version="2005-1">
  <head><meta name="dtb:uid" content="urn:uuid:picopure-welcome-guide-v1"/></head>
  <docTitle><text>墨简·上手手札</text></docTitle>
  <navMap>
    <navPoint id="n1" playOrder="1">
      <navLabel><text>第一章 三秒掌握单手盲操</text></navLabel>
      <content src="ch1.xhtml"/>
    </navPoint>
    <navPoint id="n2" playOrder="2">
      <navLabel><text>第二章 中文精排、插图与查词</text></navLabel>
      <content src="ch2.xhtml"/>
    </navPoint>
    <navPoint id="n3" playOrder="3">
      <navLabel><text>第三章 八大格式、双模传书与零耗电休眠</text></navLabel>
      <content src="ch3.xhtml"/>
    </navPoint>
  </navMap>
</ncx>
"""

CH1_XHTML = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops">
<head><title>第一章 三秒掌握单手盲操</title></head>
<body>
  <h1>第一章 三秒掌握单手盲操</h1>
  <p>欢迎开启墨简 PicoPure 纯本地阅读之旅！本手札预置于芯片内部的 LittleFS 抗掉电安全分区，即便尚未插入 TF 存储卡，您也可立即体验翻页、版式调节、页内注释与离线查词。</p>
  <p>机身下巴设有三颗电容按键：短按左键 KEY1 上一页，短按右键 KEY3 下一页，短按中键 KEY2（或轻触屏幕中区）呼出快捷控制浮层。记住唯一逃生口诀：在任意界面长按中键 KEY2 满 500 ms，即可一键回到本地书架<a epub:type="noteref" href="#fn1">[注 1]</a>！</p>
  <figure>
    <img src="images/guide_map.png" alt="触控三段热区与机身按键分布图"/>
    <figcaption>▲ 图 1-1 触控热区、下巴三键与电源键示意（轻触可放大）</figcaption>
  </figure>
  <p>侧卧换左手单手握持时，可在快捷菜单将屏幕切换为 180 度左手倒握，或旋转为 90 度横屏双栏书页模式，按键方向会自动跟随手指直觉镜像映射。</p>
  <aside epub:type="footnote" id="fn1">
    <p>【注 1 · 全局逃生键】无论身处章节目录、字体精调面板还是系统设置页，长按中间电容键 KEY2 均会立即保存当前阅读锚点并回到书架主页，彻底告别多层返回迷路。</p>
  </aside>
</body>
</html>
"""

CH2_XHTML = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops">
<head><title>第二章 中文精排、插图与查词</title></head>
<body>
  <h1>第二章 中文精排、插图与查词</h1>
  <p>暮色四合，北风卷着碎雨扑打在驿站的木格窗纸上。“一日色变，两日香变，三日味变。”李善德合上公元 755 年的账册与算筹，指尖在双层瓮<a epub:type="noteref" href="#fn2">[注 2]</a>草图上轻轻敲击——自岭南至长安 4600 里水陆驿道尽在眼前。</p>
  <p>细看上段文字：墨简遵循 W3C 中文排版需求规范，自动执行行首行尾标点禁则、连续标点半宽挤压（如句号接后引号“。””紧凑连贯），并在汉字与数字 755、英文 W3C 之间自动插入 0.22 em 盘古呼吸微间距。</p>
  <p>遇到生僻词或想收藏精彩段落（例如上文中的“暮色四合”或“算筹”），只需长按正文任意字词约 0.4 秒，底部即刻弹出「离线查词 / 摘录此句」双签浮层：默认展示离线词典释义并支持缩字、扩词与摘词，轻点顶部「摘录此句」页签即可自由选句并记入读书摘录。</p>
  <aside epub:type="footnote" id="fn2">
    <p>【注 2 · 双层瓮】唐代岭南转运鲜果的古法保鲜容器，内瓮密封鲜荔枝，外层夹腔注寒水或冰块隔绝暑气，免跨页跳转即可阅览注释。</p>
  </aside>
</body>
</html>
"""

CH3_XHTML = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml">
<head><title>第三章 八大格式、双模传书与零耗电休眠</title></head>
<body>
  <h1>第三章 八大格式、双模传书与零耗电休眠</h1>
  <p>墨简严守“纯本地优先”原则：日常阅读与待机期间 100% 物理关断 Wi-Fi 与蓝牙射频，实现零射频待机损耗。</p>
  <p>本地书库原生直读 8 种主流电子书格式：TXT、EPUB 2/3、Markdown (.md)、MOBI / AZW / PRC（含 PalmDOC 压缩）、FB2 (.fb2 / .fb2.zip)、CBZ 漫画压缩包、HTML 以及 RTF 文档；同时支持外置 TTF / OTF / TTC 中文字体与 .pdict / StarDict 离线词典。</p>
  <p>导入藏书或字体有两种便捷方式：一是在设置页开启“手机扫码传书”，墨水屏会生成高对比度双二维码，手机相机扫码即可在浏览器上传书籍、字体与词典（闲置 5 分钟自动断电关闭射频）；二是通过数据线连接电脑开启“USB U 盘模式”，将文件直接拖入 TF 卡的 Books、Fonts 或 Dicts 目录。</p>
  <p>放下设备时，短按机身右侧边框中部的实体电源键即可“定格当前阅读页”进入零耗电休眠，电容触控芯片同步深度休眠以防放入口袋误触翻页；再次短按电源键即可秒醒继续静读。</p>
</body>
</html>
"""


def main() -> int:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    png_bytes = make_guide_diagram_png()
    with zipfile.ZipFile(OUT, "w") as zf:
        mi = zipfile.ZipInfo("mimetype", date_time=(2026, 1, 1, 0, 0, 0))
        mi.compress_type = zipfile.ZIP_STORED
        zf.writestr(mi, b"application/epub+zip")
        for arcname, payload in (
            ("META-INF/container.xml", CONTAINER_XML.encode("utf-8")),
            ("OEBPS/content.opf", CONTENT_OPF.encode("utf-8")),
            ("OEBPS/toc.ncx", TOC_NCX.encode("utf-8")),
            ("OEBPS/ch1.xhtml", CH1_XHTML.encode("utf-8")),
            ("OEBPS/ch2.xhtml", CH2_XHTML.encode("utf-8")),
            ("OEBPS/ch3.xhtml", CH3_XHTML.encode("utf-8")),
            ("OEBPS/images/guide_map.png", png_bytes),
        ):
            zi = zipfile.ZipInfo(arcname, date_time=(2026, 1, 1, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zf.writestr(zi, payload)
    print(f"wrote {OUT} ({OUT.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
