#!/usr/bin/env python3
"""把 TTF 烘成多尺寸 8-bit Alpha 位图字体（.sfont）。

格式：
  magic[8] = "SLYFSF01"
  u32 version = 1
  u32 size_count
  每个尺寸 24 字节：cell_w, cell_h, first, count, offset, bytes
  数据区：逐字形 cell_w*cell_h 字节 alpha
"""
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFont


def bake_size(font_path, cell_w, cell_h, first, count):
    px = max(8, int(cell_h * 0.75))
    font = ImageFont.truetype(font_path, px)
    glyphs = []
    for cp in range(first, first + count):
        img = Image.new("L", (cell_w, cell_h), 0)
        draw = ImageDraw.Draw(img)
        ch = chr(cp)
        try:
            bbox = draw.textbbox((0, 0), ch, font=font)
        except Exception:
            bbox = None
        if bbox:
            gw = bbox[2] - bbox[0]
            gh = bbox[3] - bbox[1]
            x = max(0, (cell_w - gw) // 2 - bbox[0])
            baseline = int(cell_h * 0.78)
            y = baseline - gh - bbox[1]
            draw.text((x, y), ch, fill=255, font=font)
        glyphs.append(img.tobytes())
    return b"".join(glyphs)


def write_preview(path, font_path, cell_w, cell_h, first, count, cols=32):
    px = max(8, int(cell_h * 0.75))
    font = ImageFont.truetype(font_path, px)
    rows = (count + cols - 1) // cols
    img = Image.new("RGB", (cols * cell_w, rows * cell_h), (18, 18, 18))
    draw = ImageDraw.Draw(img)
    for i, cp in enumerate(range(first, first + count)):
        cx = (i % cols) * cell_w
        cy = (i // cols) * cell_h
        draw.text((cx, cy), chr(cp), fill=(230, 230, 230), font=font)
    img.save(path)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    font_path = os.path.join(root, "fonts", "ubuntu-mono", "UbuntuMono-Regular.ttf")
    out = os.path.join(root, "assets", "fonts", "UbuntuMono-Smooth.sfont")
    sizes = [(8, 16), (16, 32), (24, 48), (32, 64)]
    first, count = 0x20, 0xE0

    payloads = []
    for cw, ch in sizes:
        payloads.append(bake_size(font_path, cw, ch, first, count))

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
        for b in blobs:
            f.write(b)
    print("wrote", out, os.path.getsize(out), "bytes")

    prev_dir = os.path.join(root, "assets", "fonts", "preview")
    os.makedirs(prev_dir, exist_ok=True)
    for cw, ch in sizes:
        p = os.path.join(prev_dir, f"smooth-{cw}x{ch}.png")
        write_preview(p, font_path, cw, ch, first, count)
        print("preview", p)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
