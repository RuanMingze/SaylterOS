#!/usr/bin/env python3
"""把 TTF 烘成多尺寸 8-bit Alpha 位图字体（.sfont）。

格式：
  magic[8] = "SLYFSF01"
  u32 version = 1
  u32 size_count
  每个尺寸 24 字节：cell_w, cell_h, first, count, offset, bytes
  数据区：逐字形 cell_w*cell_h 字节 alpha

排版规则：
  - 字号按单元格高度取 0.9 em。这个比例已经超过单元格宽度能容纳的
    上限（Ubuntu Mono 的 advance 是 0.6 em，16px 宽最多容纳 26px），
    所以字形在水平方向按 advance 归一化压缩到单元格宽度：纵向不变形，
    横向压掉 8% 左右。终端点阵字本来就是"窄高"比例，等比缩放反而
    显得字小；压缩后大写高度接近 16x32 点阵的 21px。
  - 所有字符共享同一个基线，用 anchor="ls" 直接落在基线上。
    不能用"字形墨迹底部对齐基线"的做法：y/g/p 这类带下伸部的
    字母会被整体上移，看起来像浮在中间；
  - 水平位置按字体的固定 advance 对齐，而不是每个字形各自居中，
    否则 ink 宽度不同的字符会左右抖动。

字重规则：
  Ubuntu Mono Regular 在 26px 下笔画只有 2px，经抗锯齿降采样后
  灰度被摊薄，终端里看起来"发虚、太细"。这里做两件事：
    1. 4 倍超采样渲染，再做形态学膨胀（MaxFilter）后再降采样，
       等效把笔画加粗 0.25~0.75 像素，且边缘仍是平滑覆盖率；
    2. gamma 提升，把中间灰度往前景推，减少"灰蒙蒙"的观感。
  加粗量按字号递增：小字号笔画本来就细，膨胀过头会糊成一团。
"""
import os
import struct

from PIL import Image, ImageDraw, ImageFont, ImageFilter

# 字号相对单元格高度的比例。超过 0.9 会把 ascent/descent 挤出格子。
CELL_H_TO_PX = 0.9

# 超采样倍数。4 倍下 MaxFilter(5) 等效原始尺度 0.5 像素膨胀。
SUPERSAMPLE = 4

# 覆盖率 gamma：1.0 为原样，越小越实。
ALPHA_GAMMA = 0.9


def px_for_cell(cell_h):
    return max(8, int(round(cell_h * CELL_H_TO_PX)))


def dilation_for_cell(cell_h):
    """返回超采样画布上的 MaxFilter 半径（奇数），1 表示不膨胀。

    加粗量要克制：4 倍超采样下半径 3 等效原始尺度 0.25 像素，
    已经能把"发虚"的观感压住；再大一档（0.5 像素）在 16px 宽的
    单元格里会让笔画挤在一起，终端整屏看起来像加粗黑体。"""
    if cell_h >= 48:
        return 5
    if cell_h >= 24:
        return 3
    return 1


def face_metrics(font_path, cell_w, cell_h):
    """返回 (4x 字体, 原始 px, 基线 y, 水平笔距 advance)。

    垂直方向按 ascent/descent 在单元格内居中；水平方向不再按单元格
    宽度排 advance，而是把整条 advance 归一化到 cell_w（见 bake_size）。
    """
    px = px_for_cell(cell_h)
    font4 = ImageFont.truetype(font_path, px * SUPERSAMPLE)

    asc4, desc4 = font4.getmetrics()
    asc = asc4 / SUPERSAMPLE
    desc = desc4 / SUPERSAMPLE
    span = asc + desc

    baseline = (cell_h - span) / 2.0 + asc
    if baseline < asc:
        baseline = asc
    if baseline > cell_h - desc:
        baseline = cell_h - desc

    advance = font4.getlength("M") / SUPERSAMPLE
    return font4, px, baseline, advance


def gamma_lut(gamma):
    return [min(255, int((i / 255.0) ** gamma * 255)) for i in range(256)]


def bake_size(font_path, cell_w, cell_h, first, count):
    font4, _px, baseline, advance = face_metrics(font_path, cell_w, cell_h)
    radius = dilation_for_cell(cell_h)
    lut = gamma_lut(ALPHA_GAMMA)

    # 画布四周留 1 原始像素的余量：膨胀在画布边缘会被 Pillow 缩小邻域，
    # 造成字形贴边处只朝内加粗。留边后四向一致，再裁回单元格。
    #
    # 横向只在 advance 超过单元格宽度时才压缩；Ubuntu Mono 的 advance
    # 是 0.5 em，29px 字号下只有 14.5px，仍小于 16px 格宽，所以这里
    # 保持原始比例、把字形居中，不做任何拉伸——拉伸会连笔画一起加粗。
    draw_w = advance if advance > cell_w else float(cell_w)
    x0 = (draw_w - advance) / 2.0
    pad = 1
    canvas_w = int(round((draw_w + pad * 2) * SUPERSAMPLE))
    canvas_h = (cell_h + pad * 2) * SUPERSAMPLE
    crop_box = (pad * SUPERSAMPLE, pad * SUPERSAMPLE,
                int(round((pad + draw_w) * SUPERSAMPLE)),
                (pad + cell_h) * SUPERSAMPLE)

    glyphs = []
    for cp in range(first, first + count):
        big = Image.new("L", (canvas_w, canvas_h), 0)
        draw = ImageDraw.Draw(big)
        draw.text(((x0 + pad) * SUPERSAMPLE, (baseline + pad) * SUPERSAMPLE),
                  chr(cp), font=font4, anchor="ls", fill=255)
        if radius > 1:
            big = big.filter(ImageFilter.MaxFilter(radius))
        img = big.crop(crop_box).resize((cell_w, cell_h), Image.LANCZOS)
        glyphs.append(img.point(lut).tobytes())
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
        _font, px, baseline, advance = face_metrics(font_path, cw, ch)
        metrics.append((cw, ch, px, baseline, advance, dilation_for_cell(ch)))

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

    for cw, ch, px, baseline, advance, dil in metrics:
        scale = cw / advance if advance > cw else 1.0
        print("  cell {}x{} -> {}px, baseline={:.2f}, advance={:.2f} "
              "(x-scale {:.3f}), dilate={}".format(
                  cw, ch, px, baseline, advance, scale, dil))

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
