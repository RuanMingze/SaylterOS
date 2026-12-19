#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_han_font.py - 生成 SaylterOS 分页式点阵字库（.sfont v2）

设计目标
--------
覆盖中日韩统一表意文字基本区与扩展 A/B/C/D/E/F/G，收录假名与
CJK 标点，且不使用"收敛字符集"来换取内存——字库文件可以很大，
内存占用必须恒定。做法抄 Windows 的字体缓存架构：

  * 字库文件等价于字体文件（只读数据源），内核常开一个句柄；
  * 索引表常驻（约 1MB，连续物理页，不占 6MB 内核堆）；
  * 字形数据按需读（slyzfs_seek + 4KB 页缓存），用 LRU 字形缓存
    保存最近用过的字形，命中后零 I/O；
  * 常用字额外存 48×48 高清档，供标题等大字号路径使用；正文
    始终用 32×32 档，保证与 ASCII 16×32 的 2:1 比例。

字形来源（全部 SIL Open Font License 1.1）
  * 基本区 / 扩展 A / 标点：Noto Sans SC
  * Big5 独有字：Noto Sans TC
  * 假名：Noto Sans JP
  * 扩展 B/C/D/E/F：Plangothic P1（基于思源黑体补字）
  * 扩展 G：Plangothic P2

文件格式 SFONT v2（小端）
  header 64B
    0   char[4] magic "SFON"
    4   u16 version 2
    6   u16 flags   0
    8   u16 cell_lo 32
    10  u16 cell_hi 48
    12  u32 count
    16  u32 index_off (64)
    20  u32 index_size (count*12)
    24  u32 data_off
    28  u32 data_size
    32  u32 crc32     (index 区 CRC-32)
    36  u32 glyph_crc (data 区 CRC-32)
    40  char[24] name
  index: count × 12B，按 code 升序
    u32 code
    u16 flags   bit0 = 该字另有 48×48 档
    u16 reserved
    u32 offset  相对 data_off
  data: 按码位顺序；每字先 32×32 档（32 行 u32 = 128B），
        若 flags.bit0 则紧跟 48×48 档（48 行 × 2 个 u32 = 384B，
        每行第一个 u32 是该行左 32 位，第二个 u32 的最高 16 位
        是该行右 16 位）。

用法
----
  python tools/gen_han_font.py
  python tools/gen_han_font.py --preview --skip-hi
"""

import argparse
import json
import os
import struct
import sys
import zlib

from PIL import Image, ImageDraw, ImageFont
from fontTools.ttLib import TTFont

CELL_LO = 32
CELL_HI = 48
WORK = 64
DRAW_X = 16
BASELINE = 48
THRESHOLD = 110
MAGIC = b"SFON"
VERSION = 2
FONT_NAME = "Saylter Han"

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

KANA = (set(range(0x3040, 0x3100)) | set(range(0xFF66, 0xFFA0)))
PUNCT = (set(range(0x3000, 0x3040)) |
         set(range(0xFF01, 0xFF61)) |
         set(range(0xFFE0, 0xFFE7)))

RANGES = [
    ("URO", 0x4E00, 0x9FFF),
    ("ExtA", 0x3400, 0x4DBF),
    ("ExtB", 0x20000, 0x2A6DF),
    ("ExtC", 0x2A700, 0x2B73F),
    ("ExtD", 0x2B740, 0x2B81F),
    ("ExtE", 0x2B820, 0x2CEAF),
    ("ExtF", 0x2CEB0, 0x2EBEF),
    ("ExtG", 0x30000, 0x3134F),
]


def gb2312_level1():
    """GB2312 一级汉字（区 16..55，3755 字），用于 48×48 高清档。"""
    out = set()
    for qu in range(16, 56):
        for wei in range(1, 95):
            try:
                s = bytes([0xA0 + qu, 0xA0 + wei]).decode("gb2312")
            except UnicodeDecodeError:
                continue
            if len(s) == 1 and ord(s) >= 0x80:
                out.add(ord(s))
    return out


def big5_common():
    """Big5 常用字区（0xA440-0xC67E，5401 字），用于 48×48 高清档。"""
    out = set()
    for hi in range(0xA4, 0xC7):
        for lo in list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF)):
            try:
                s = bytes([hi, lo]).decode("big5")
            except UnicodeDecodeError:
                continue
            if len(s) == 1 and ord(s) >= 0x80:
                out.add(ord(s))
    return out


def cjk_of_text(text):
    out = set()
    for ch in text:
        cp = ord(ch)
        if (0x2E80 <= cp <= 0x9FFF or 0xF900 <= cp <= 0xFAFF or
                0x20000 <= cp <= 0x3134F):
            out.add(cp)
        elif 0x3000 <= cp <= 0x30FF or 0xFF00 <= cp <= 0xFFEF:
            out.add(cp)
    return out


def language_pack_chars(lang_dir):
    out = set()
    if not os.path.isdir(lang_dir):
        return out
    for name in sorted(os.listdir(lang_dir)):
        if not name.endswith(".json"):
            continue
        with open(os.path.join(lang_dir, name), encoding="utf-8") as f:
            data = json.load(f)
        strings = data.get("strings")
        if isinstance(strings, dict):
            for text in strings.values():
                out |= cjk_of_text(text)
        for item in data.get("languages", []) if isinstance(data.get("languages"), list) else []:
            for key in ("name", "native"):
                if isinstance(item.get(key), str):
                    out |= cjk_of_text(item[key])
    return out


def source_cjk_chars(src_dir):
    out = set()
    if not os.path.isdir(src_dir):
        return out
    for base, _dirs, files in os.walk(src_dir):
        for name in files:
            if not name.endswith((".c", ".h", ".slyz3")):
                continue
            try:
                with open(os.path.join(base, name), encoding="utf-8", errors="ignore") as f:
                    out |= cjk_of_text(f.read())
            except OSError:
                continue
    return out


class Source:
    """一个字体来源：负责渲染并给出统一的基线平移。

    覆盖判定直接读 cmap：Pillow 在缺字时会画 .notdef 方框，
    用 getmask().getbbox() 判断会把"没有这个字"当成"有这个字"，
    最终在界面上留下一个方框——正是本次要消灭的东西。
    """

    def __init__(self, key, path, refs):
        self.key = key
        self.path = path
        self.lo = ImageFont.truetype(path, CELL_LO)
        self.hi = None
        self.refs = refs
        self.shift_lo = self._calibrate(self.lo)
        self.shift_hi = None
        tt = TTFont(path, lazy=True)
        self.cmap = set(tt.getBestCmap().keys())
        tt.close()

    def ensure_hi(self):
        if self.hi is None:
            self.hi = ImageFont.truetype(self.path, CELL_HI)
            self.shift_hi = self._calibrate(self.hi)

    def _render(self, font, cp):
        img = Image.new("L", (WORK, WORK), 0)
        draw = ImageDraw.Draw(img)
        draw.text((DRAW_X, BASELINE), chr(cp), font=font, fill=255, anchor="ls")
        return img

    def _calibrate(self, font):
        best_h = -1
        best_box = None
        for ref in self.refs:
            box = self._render(font, ref).getbbox()
            if not box:
                continue
            h = box[3] - box[1]
            if h > best_h:
                best_h = h
                best_box = box
        if not best_box:
            raise RuntimeError("cannot calibrate %s" % self.path)
        cell = CELL_HI if font is self.hi else CELL_LO
        x0, y0, x1, y1 = best_box
        w = x1 - x0
        h = y1 - y0
        sx = (cell - w) // 2 - x0
        sy = (cell - h) // 2 - y0
        return sx, sy

    def has(self, cp):
        return cp in self.cmap

    def rows(self, cp, hi):
        if hi:
            self.ensure_hi()
            font = self.hi
            shift = self.shift_hi
            cell = CELL_HI
        else:
            font = self.lo
            shift = self.shift_lo
            cell = CELL_LO
        img = self._render(font, cp)
        raw = img.tobytes()
        sx, sy = shift
        out = []
        for r in range(cell):
            src_y = r - sy
            if not (0 <= src_y < WORK):
                out.append(0)
                continue
            base = src_y * WORK
            bits = 0
            for c in range(cell):
                src_x = c - sx
                if 0 <= src_x < WORK and raw[base + src_x] >= THRESHOLD:
                    bits |= 1 << (cell - 1 - c)
            out.append(bits)
        return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sc", default=os.path.join(ROOT, "fonts", "noto-sans-sc", "NotoSansSC-VF.ttf"))
    ap.add_argument("--tc", default=os.path.join(ROOT, "fonts", "noto-sans-tc", "NotoSansTC-VF.ttf"))
    ap.add_argument("--jp", default=os.path.join(ROOT, "fonts", "noto-sans-jp", "NotoSansJP-VF.ttf"))
    ap.add_argument("--p1", default=os.path.join(ROOT, "fonts", "plangothic", "PlangothicP1-Regular.ttf"))
    ap.add_argument("--p2", default=os.path.join(ROOT, "fonts", "plangothic", "PlangothicP2-Regular.ttf"))
    ap.add_argument("--out", default=os.path.join(ROOT, "assets", "fonts", "saylter-han.sfont"))
    ap.add_argument("--preview", action="store_true")
    ap.add_argument("--skip-hi", action="store_true", help="不生成 48×48 高清档（调试用）")
    args = ap.parse_args()

    for path in (args.sc, args.tc, args.jp, args.p1, args.p2):
        if not os.path.isfile(path):
            raise SystemExit("font not found: %s" % path)

    sources = {
        "sc": Source("sc", args.sc, [0x56FD, 0x4E2D, 0x6C38]),
        "tc": Source("tc", args.tc, [0x570B, 0x4E2D, 0x6C38]),
        "jp": Source("jp", args.jp, [0x56FD, 0x4E2D, 0x6C38]),
        "p1": Source("p1", args.p1, [0x20000, 0x20001, 0x20002, 0x3400]),
        "p2": Source("p2", args.p2, [0x30000, 0x30001, 0x30002]),
    }
    for key, src in sources.items():
        print("source %-2s %-26s shift_lo=(%d,%d)"
              % (key, os.path.basename(src.path), src.shift_lo[0], src.shift_lo[1]))

    gb1 = gb2312_level1()
    b5 = big5_common()
    packs = language_pack_chars(os.path.join(ROOT, "assets", "lang"))
    srcs = source_cjk_chars(os.path.join(ROOT, "src", "kernel"))
    hi_set = gb1 | b5 | packs | srcs
    if args.skip_hi:
        hi_set = set()

    chars = set()
    for name, lo, hi in RANGES:
        chars |= set(range(lo, hi + 1))
    chars |= KANA | PUNCT | packs | srcs
    chars = sorted(c for c in chars if c >= 0x20)
    print("charset: %d code points, hi-res set %d" % (len(chars), len(hi_set)))

    def pick(cp):
        if cp in KANA:
            order = ["jp", "sc", "tc"]
        elif 0x3400 <= cp <= 0x4DBF:
            order = ["sc", "tc", "jp", "p1"]
        elif 0x4E00 <= cp <= 0x9FFF:
            if cp in b5 and cp not in gb1:
                order = ["tc", "sc", "jp", "p1"]
            else:
                order = ["sc", "tc", "jp", "p1"]
        elif 0x20000 <= cp <= 0x2A6DF or 0x2A700 <= cp <= 0x2EBEF:
            order = ["p1", "p2"]
        elif 0x30000 <= cp <= 0x3134F:
            order = ["p2", "p1"]
        else:
            order = ["sc", "tc", "jp", "p1"]
        for key in order:
            if sources[key].has(cp):
                return key
        return None

    index = []
    data = bytearray()
    empty = []
    used = {"sc": 0, "tc": 0, "jp": 0, "p1": 0, "p2": 0}
    hi_count = 0
    for i, cp in enumerate(chars):
        key = pick(cp)
        if key is None:
            empty.append(cp)
            rows = [0] * CELL_LO
            src_rows_hi = None
        else:
            used[key] += 1
            rows = sources[key].rows(cp, hi=False)
            src_rows_hi = sources[key].rows(cp, hi=True) if cp in hi_set else None
        if not any(rows):
            empty.append(cp)
        flags = 0
        offset = len(data)
        for v in rows:
            data += struct.pack("<I", v)
        if src_rows_hi is not None:
            flags |= 1
            hi_count += 1
            for v in src_rows_hi:
                row = v & 0xFFFFFFFF
                if CELL_HI > 32:
                    row_lo = v & 0xFFFFFFFF
                    row_hi = (v >> 32) & 0xFFFF
                    data += struct.pack("<II", row_lo, row_hi << 16)
                else:
                    data += struct.pack("<II", row, 0)
        index.append((cp, flags, offset))
        if (i + 1) % 5000 == 0:
            print("  rasterized %d/%d" % (i + 1, len(chars)))

    if empty:
        print("WARNING: %d code points without ink: %s"
              % (len(empty), " ".join("U+%04X" % c for c in empty[:30])))

    index_bytes = bytearray()
    for cp, flags, offset in index:
        index_bytes += struct.pack("<IHHI", cp, flags, 0, offset)
    index_off = 64
    data_off = index_off + len(index_bytes)
    index_crc = zlib.crc32(bytes(index_bytes)) & 0xFFFFFFFF
    data_crc = zlib.crc32(bytes(data)) & 0xFFFFFFFF
    name = FONT_NAME.encode("utf-8")[:23]

    header = struct.pack("<4sHHHHIIIIII", MAGIC, VERSION, 0, CELL_LO, CELL_HI,
                         len(index), index_off, len(index_bytes),
                         data_off, len(data), index_crc)
    header += struct.pack("<I", data_crc)
    header += name + b"\0" * (24 - len(name))
    assert len(header) == 64, len(header)

    out_dir = os.path.dirname(args.out)
    if out_dir and not os.path.isdir(out_dir):
        os.makedirs(out_dir)
    with open(args.out, "wb") as f:
        f.write(header)
        f.write(index_bytes)
        f.write(data)

    total = 64 + len(index_bytes) + len(data)
    print("wrote %s (%d bytes)" % (args.out, total))
    print("  glyphs=%d hi=%d index=%d data=%d" % (len(index), hi_count, len(index_bytes), len(data)))
    print("  sources sc/tc/jp/p1/p2 = %d/%d/%d/%d/%d"
          % (used["sc"], used["tc"], used["jp"], used["p1"], used["p2"]))
    print("  empty=%d" % len(empty))
    return 0


if __name__ == "__main__":
    sys.exit(main())
