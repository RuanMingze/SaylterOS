#!/usr/bin/env python3
"""把 TTF 烘成多尺寸 8-bit Alpha 位图字体（.sfont）。

格式：
  magic[8] = "SLYFSF01"
  u32 version = 1
  u32 size_count
  每个尺寸 24 字节：cell_w, cell_h, first, count, offset, bytes
  数据区：逐字形 cell_w*cell_h 字节 alpha

排版规则：
  - 字号按单元格高度取 0.82 em，宽度上限由单元格宽度决定；
  - 所有字符共享同一个基线，用 anchor="ls" 直接落在基线上。
    不能用"字形墨迹底部对齐基线"的做法：y/g/p 这类带下伸部的
    字母会被整体上移，看起来像浮在中间；
  - 水平位置按字体的固定 advance 居中，而不是每个字形各自居中，
    否则 ink 宽度不同的字符会左右抖动。
"""
import os
import struct

from PIL import Image, ImageDraw, ImageFont

# 字号相对单元格高度的比例。再大就会超过单元格宽度
# （Ubuntu Mono 的 advance 是 0.6 em，16px 宽最多容纳约 26px 字号）。
CELL_H_TO_PX = 0.82


def face_metrics(font_path, cell_w, cell_h):
    px = max(8, int(cell_h * CELL_H_TO_PX))
    font = ImageFont.truetype(font_path, px)
    asc, desc = font.getmetrics()
    span = asc + desc
    baseline = int((cell_h - span) / 2) + asc
    if baseline < asc:
        baseline = asc
    if baseline > cell_h - desc:
        baseline = cell_h - desc
    advance = font.getlength("M")
    x0 = (cell_w - advance) / 2.0
    return font, px, baseline, x0


def bake_size(font_path, cell_w, cell_h, first, count):
    font, _px, baseline, x0 = face_metrics(font_path, cell_w, cell_h)
    glyphs = []
    for cp in range(first, first + count):
        img = Image.new("L", (cell_w, cell_h), 0)
        draw = ImageDraw.Draw(img)
        draw.text((x0, baseline), chr(cp), font=font, anchor="ls", fill=255)
        glyphs.append(img.tobytes())
    return b"".join(glyphs)


def render_sheet(data, cell_w, cell_h, count, cols, bg, fg):
    """把烘焙结果按网格拼成一张图，预览与实际渲染完全一致。"""
    rows = (count + cols - 1) // cols
    width = cols * cell_w
    height = rows * cell_h
    buf = bytearray(width * height * 3)

    for i in range(count):
        base = i * cell_w * cell_h
        gx = (i % cols) * cell_w
        gy = (i // cols) * cell_h
        for y in range(cell_h):
            row_off = (gy + y) * width
            src_off = base + y * cell_w
            for x in range(cell_w):
                a = data[src_off + x]
                idx = (row_off + gx + x) * 3
                if a == 0:
                    buf[idx] = bg[0]
                    buf[idx + 1] = bg[1]
                    buf[idx + 2] = bg[2]
                elif a == 255:
                    buf[idx] = fg[0]
                    buf[idx + 1] = fg[1]
                    buf[idx + 2] = fg[2]
                else:
                    inv = 255 - a
                    buf[idx] = (fg[0] * a + bg[0] * inv) // 255
                    buf[idx + 1] = (fg[1] * a + bg[1] * inv) // 255
                    buf[idx + 2] = (fg[2] * a + bg[2] * inv) // 255

    return Image.frombytes("RGB", (width, height), bytes(buf))


def render_atlas(data, cell_w, cell_h, count, cols):
    """RGBA 图集：背景透明，供 GUI 侧或文档直接叠色使用。"""
    rows = (count + cols - 1) // cols
    width = cols * cell_w
    height = rows * cell_h
    buf = bytearray(width * height * 4)

    for i in range(count):
        base = i * cell_w * cell_h
        gx = (i % cols) * cell_w
        gy = (i // cols) * cell_h
        for y in range(cell_h):
            row_off = (gy + y) * width
            src_off = base + y * cell_w
            for x in range(cell_w):
                a = data[src_off + x]
                idx = (row_off + gx + x) * 4
                buf[idx] = 255
                buf[idx + 1] = 255
                buf[idx + 2] = 255
                buf[idx + 3] = a

    return Image.frombytes("RGBA", (width, height), bytes(buf))


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    font_path = os.path.join(root, "fonts", "ubuntu-mono", "UbuntuMono-Regular.ttf")
    out = os.path.join(root, "assets", "fonts", "UbuntuMono-Smooth.sfont")
    sizes = [(8, 16), (16, 32), (24, 48), (32, 64)]
    first, count = 0x20, 0xE0

    payloads = []
    metrics = []
    for cw, ch in sizes:
        payloads.append(bake_size(font_path, cw, ch, first, count))
        _font, px, baseline, x0 = face_metrics(font_path, cw, ch)
        metrics.append((cw, ch, px, baseline, x0))

    header = b"SLYFSF01" + struct.pack("<II", 1, len(sizes))
    dir_size = len(sizes) * 24
    data_off = len(header) + dir_size
    entries = b""
    blobs = []
    off = data_off
    for (cw, ch), data in zip(sizes, payloads):
        entries += struct.pack("<IIIIII", cw, ch, first, count, off, len(data))
        blobs.append(data)
        off += len(data)

    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "wb") as f:
        f.write(header)
        f.write(entries)
        for blob in blobs:
            f.write(blob)
    print("wrote", out, os.path.getsize(out), "bytes")

    for cw, ch, px, baseline, x0 in metrics:
        print("  cell {}x{} -> {}px, baseline={}, pen_x={:.2f}".format(
            cw, ch, px, baseline, x0))

    prev_dir = os.path.join(root, "assets", "fonts", "preview")
    os.makedirs(prev_dir, exist_ok=True)
    for (cw, ch), data in zip(sizes, payloads):
        render_sheet(data, cw, ch, count, 32,
                     (18, 18, 18), (230, 230, 230)).save(
            os.path.join(prev_dir, "smooth-{}x{}.png".format(cw, ch)))
        render_atlas(data, cw, ch, count, 32).save(
            os.path.join(root, "assets", "fonts",
                         "UbuntuMono-Smooth-{}x{}.png".format(cw, ch)))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
