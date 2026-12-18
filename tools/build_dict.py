#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Compile MIT Chinese/English lexicons (chinese-xinhua / ECDICT / starter TSV/JSON) into sorted .pdict binary."""

from __future__ import annotations

import argparse
import csv
import json
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_OUT = ROOT / "assets" / "starter_dict.pdict"

# .pdict v1 binary layout (little-endian):
#   Header (16 bytes):
#     magic[4]       = b"PDCT"
#     version        = uint16 (1)
#     flags          = uint16 (0 = uncompressed UTF-8 payload)
#     entry_count    = uint32
#     payload_bytes  = uint32
#   Index table (entry_count * 8 bytes, sorted strictly by headword UTF-8 bytes):
#     payload_offset = uint32 (relative to payload start)
#     record_len     = uint16
#     head_len       = uint8
#     phonetic_len   = uint8
#   Payload section:
#     Each record: head_utf8[head_len] + 0x00 + phonetic_utf8[phonetic_len] + 0x00 + def_utf8[...] + 0x00

STARTER_ENTRIES: list[tuple[str, str, str]] = [
    ("暮色四合", "mù sè sì hé", "〈成语〉傍晚昏暗的天色从四面八方合拢过来，形容夜幕即将降临。"),
    ("暮色", "mù sè", "〈名〉傍晚昏暗的天色。如：暮色苍茫。"),
    ("暮", "mù", "〈名/形〉日落时，傍晚；亦指时间将尽、晚年。"),
    ("算筹", "suàn chóu", "〈名〉中国古代用来记数、筹算的竹制或木制小棍。《汉书·律历志》：“算法用竹，径一分，长六寸。”"),
    ("算", "suàn", "〈动〉核计，计数；谋划，推测。"),
    ("筹", "chóu", "〈名〉计数的用具；〈动〉谋划，筹措。"),
    ("蓑衣", "suō yī", "〈名〉用棕榈皮或蓑草编成的雨衣。唐·张志和：“青箬笠，绿蓑衣，斜风细雨不须归。”"),
    ("蓑", "suō", "〈名〉蓑草；草制雨具。"),
    ("双层瓮", "shuāng céng wèng", "〈名〉古法保鲜容器，内层置鲜果密封，外层夹腔注寒水或冰块隔绝暑气。"),
    ("瓮", "wèng", "〈名〉一种口小腹大的陶器，多用来盛水、酒或腌菜。"),
    ("急脚递", "jí jiǎo dì", "〈名〉唐宋驿传制度中最快的一等军情与紧急公文传递，日行四百至五百里。"),
    ("驿站", "yì zhàn", "〈名〉古代供传递公文的人或往来官员中途换马、食宿的处所。"),
    ("驿道", "yì dào", "〈名〉古代设有驿站的交通干道。"),
    ("驿", "yì", "〈名〉旧时传递公文的马或站点。"),
    ("岭南", "lǐng nán", "〈名〉中国南方五岭以南地区的统称，大致包括今广东、广西及海南一带。"),
    ("长安", "cháng ān", "〈名〉中国古典都城名（今陕西西安），周、秦、汉、隋、唐等朝代定都于此。"),
    ("荔枝", "lì zhī", "〈名〉常绿乔木，果实球形，果肉晶莹多汁，产于中国南方。白居易《荔枝图序》：“一日而色变，二日而香变，三日而味变。”"),
    ("墨简", "mò jiǎn", "〈专名〉PicoPure 纯本地中文墨水屏阅读固件，取笔墨纸砚与竹简静读之意。"),
    ("手札", "shǒu zhá", "〈名〉亲笔写的书信或随手记录的短篇册页。"),
    ("盲操", "máng cāo", "〈动〉无需眼睛注视屏幕按键位置，仅凭肌肉记忆与触觉单手完成翻页等操作。"),
    ("禁则", "jìn zé", "〈排版〉中文排版避头尾规则，禁止逗句号等出现在行首、前引号等出现在行尾。"),
    ("盘古之白", "pán gǔ zhī bái", "〈排版〉在中文汉字与半角英文字母、数字之间自动留出约四分之一字宽的视觉呼吸间距。"),
    ("空山", "kōng shān", "〈名〉幽静空旷的山林。王维《鹿柴》：“空山不见人，但闻人语响。”"),
    ("返景", "fǎn yǐng", "〈名〉同“返影”，夕阳返照的光影。"),
    ("幽篁", "yōu huáng", "〈名〉幽深茂密的竹林。"),
    ("长啸", "cháng xiào", "〈动〉撮口发出悠长而清越的声音，古人常以此抒发胸臆。"),
    ("蓑笠", "suō lì", "〈名〉蓑衣和斗笠。柳宗元《江雪》：“孤舟蓑笠翁，独钓寒江雪。”"),
    ("乡土", "xiāng tǔ", "〈名〉本乡本土；世代定居依附土地的社会生活形态。"),
    ("惊涛骇浪", "jīng tāo hài làng", "〈成语〉凶猛而使人害怕的波涛，常比喻险恶的环境或剧烈的动荡。"),
    ("力透纸背", "lì tòu zhǐ bèi", "〈成语〉形容书法刚劲有力，或文章立意深刻精辟。"),
    ("微熹", "wēi xī", "〈形〉天刚亮时阳光微弱的样子。如：天光微熹。"),
    ("阅读", "yuè dú", "〈动〉看书或阅览文字材料并领会其内容。"),
    ("书架", "shū jià", "〈名〉存放、陈列图书的架格或目录视图。"),
    ("eink", "/ˈiː ɪŋk/", "n. 电子墨水（电泳显示技术），靠微胶囊黑白粒子物理移动反射环境光成像，静态保持零耗电。"),
    ("epub", "/ˈiːpʌb/", "n. 开放电子书标准格式（Electronic Publication），内含流式 XHTML 章节、目录与插图。"),
    ("littlefs", "/ˈlɪtl ɛf ɛs/", "n. 专为微控制器 Flash 设计的抗掉电文件系统，采用写时复制（COW）机制保障断电零损坏。"),
    ("w3c", "/ˌdʌbljuː θriː ˈsiː/", "abbr. 万维网联盟（World Wide Web Consortium），制定了《中文排版需求》(CLReq) 等出版标准。"),
    ("reader", "/ˈriːdər/", "n. 读者；阅读器；读本。"),
]


def load_chinese_xinhua_json(path: Path) -> list[tuple[str, str, str]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    out: list[tuple[str, str, str]] = []
    for item in data:
        if "word" in item:
            head = str(item.get("word", "")).strip()
            py = str(item.get("pinyin", "")).strip()
            exp = str(item.get("explanation") or item.get("more") or "").strip()
            if head and exp:
                out.append((head, py, exp))
        elif "ci" in item:
            head = str(item.get("ci", "")).strip()
            exp = str(item.get("explanation", "")).strip()
            if head and exp:
                out.append((head, "", exp))
    return out


def load_ecdict_csv(path: Path, max_rows: int = 30000) -> list[tuple[str, str, str]]:
    out: list[tuple[str, str, str]] = []
    with path.open("r", encoding="utf-8", errors="ignore") as f:
        reader = csv.DictReader(f)
        for row in reader:
            word = (row.get("word") or "").strip().lower()
            trans = (row.get("translation") or row.get("definition") or "").strip().replace("\\n", "；")
            phon = (row.get("phonetic") or "").strip()
            if word and trans:
                out.append((word, f"/{phon}/" if phon else "", trans))
                if len(out) >= max_rows:
                    break
    return out


def compile_pdict(entries: list[tuple[str, str, str]], out_path: Path) -> int:
    dedup: dict[bytes, tuple[bytes, bytes, bytes]] = {}
    for head, py, definition in entries:
        hb = head.strip().encode("utf-8")
        pb = py.strip().encode("utf-8")[:255]
        db = " ".join(definition.strip().splitlines()).encode("utf-8")
        if not hb or len(hb) > 255 or not db:
            continue
        if len(hb) + len(pb) + len(db) + 3 > 65000:
            db = db[: 65000 - len(hb) - len(pb) - 3]
        dedup[hb] = (hb, pb, db)

    sorted_keys = sorted(dedup.keys())
    index_buf = bytearray()
    payload_buf = bytearray()
    for hb in sorted_keys:
        head_b, py_b, def_b = dedup[hb]
        offset = len(payload_buf)
        rec = head_b + b"\x00" + py_b + b"\x00" + def_b + b"\x00"
        index_buf.extend(struct.pack("<IHBB", offset, len(rec), len(head_b), len(py_b)))
        payload_buf.extend(rec)

    header = struct.pack("<4sHHII", b"PDCT", 1, 0, len(sorted_keys), len(payload_buf))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(header + index_buf + payload_buf)
    return len(sorted_keys)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build PicoPure .pdict offline dictionary.")
    parser.add_argument("--xinhua", type=Path, nargs="*", default=[], help="chinese-xinhua word/idiom/ci JSON files")
    parser.add_argument("--ecdict", type=Path, default=None, help="ECDICT CSV file")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help="Output .pdict file")
    args = parser.parse_args()

    entries = list(STARTER_ENTRIES)
    for jp in args.xinhua:
        if jp.is_file():
            entries.extend(load_chinese_xinhua_json(jp))
    if args.ecdict and args.ecdict.is_file():
        entries.extend(load_ecdict_csv(args.ecdict))

    n = compile_pdict(entries, args.out)
    print(f"wrote {args.out} ({args.out.stat().st_size} bytes, {n} entries)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
