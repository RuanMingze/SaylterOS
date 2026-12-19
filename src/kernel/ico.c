/* ============================================================
 * ico.c - Windows ICO 图标解码实现
 * ------------------------------------------------------------
 * ICO 文件结构：
 *   ICONDIR { u16 reserved; u16 type; u16 count; }
 *   ICONDIRENTRY × count { u8 w; u8 h; u8 colors; u8 reserved;
 *                          u16 planes; u16 bitcount;
 *                          u32 bytes; u32 offset; }
 *   每个条目的载荷要么是 DIB（无 BMP 文件头），要么是完整 PNG。
 *
 * DIB 条目的高度字段是"实际高度 × 2"，因为像素之后还跟着 1bpp 的
 * AND 掩码。掩码位为 1 表示透明，行按 4 字节对齐。32 位图经常把
 * alpha 全写成 0 并依赖掩码，所以这里先探测 alpha 是否真的有效，
 * 无效时退回掩码。
 * ============================================================ */

#include <stdint.h>

#include "ico.h"

#define ICO_TYPE_ICON 1
#define ICO_TYPE_CUR  2

static uint16_t ico_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t ico_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int ico_is(const uint8_t *data, int size) {
    if (!data || size < 6 + 16) return 0;
    if (ico_rd16(data) != 0) return 0;
    uint16_t type = ico_rd16(data + 2);
    if (type != ICO_TYPE_ICON && type != ICO_TYPE_CUR) return 0;
    uint16_t count = ico_rd16(data + 4);
    if (count == 0 || count > ICO_MAX_ENTRIES) return 0;
    if ((uint32_t)size < 6u + (uint32_t)count * 16u) return 0;
    return 1;
}

/* 条目声明的边长：0 在 ICO 里表示 256。 */
static int ico_entry_side(uint8_t v) {
    return v == 0 ? 256 : (int)v;
}

int ico_best_index(const uint8_t *data, int size) {
    if (!ico_is(data, size)) return -1;

    int count = (int)ico_rd16(data + 4);
    int best = -1;
    int best_area = -1;
    int best_bits = -1;

    for (int i = 0; i < count; i++) {
        const uint8_t *e = data + 6 + i * 16;
        int w = ico_entry_side(e[0]);
        int h = ico_entry_side(e[1]);
        int bits = (int)ico_rd16(e + 6);
        uint32_t bytes = ico_rd32(e + 8);
        uint32_t off = ico_rd32(e + 12);

        if (w < 1 || h < 1 || w > ICO_MAX_DIMENSION || h > ICO_MAX_DIMENSION) continue;
        if (bytes == 0) continue;
        if (off > (uint32_t)size || bytes > (uint32_t)size - off) continue;

        int area = w * h;
        if (area > best_area || (area == best_area && bits > best_bits)) {
            best = i;
            best_area = area;
            best_bits = bits;
        }
    }
    return best;
}

/* ---------------- DIB 解码 ---------------- */

static int ico_decode_dib(const uint8_t *res, int res_size, ImgBitmap *out) {
    if (res_size < 40) return 0;

    uint32_t hdr = ico_rd32(res);
    if (hdr < 40 || hdr > (uint32_t)res_size) return 0;

    int32_t w = (int32_t)ico_rd32(res + 4);
    int32_t h2 = (int32_t)ico_rd32(res + 8);
    int planes = (int)ico_rd16(res + 12);
    int bpp = (int)ico_rd16(res + 14);
    uint32_t compression = ico_rd32(res + 16);
    uint32_t clr_used = ico_rd32(res + 32);

    if (planes != 1) return 0;
    if (w <= 0 || w > ICO_MAX_DIMENSION) return 0;

    /* DIB 高度是实际高度的两倍（像素 + AND 掩码）。也存在只写实际
     * 高度的非标准文件，这里两种都接受。 */
    int height_field = (int)(h2 < 0 ? -h2 : h2);
    int has_mask = 1;
    int h = height_field;
    if (height_field >= 2 && (height_field % 2) == 0) {
        h = height_field / 2;
    } else {
        has_mask = 0;
        h = height_field;
    }
    if (h <= 0 || h > ICO_MAX_DIMENSION) return 0;

    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) return 0;
    if (compression != 0) return 0;

    uint32_t palette_count = 0;
    if (bpp <= 8) {
        palette_count = clr_used ? clr_used : (1u << bpp);
        if (palette_count == 0 || palette_count > 256u) return 0;
    }

    uint32_t palette_bytes = palette_count * 4u;
    uint32_t pixel_off = hdr + palette_bytes;
    uint32_t row_bytes = ((uint32_t)bpp * (uint32_t)w + 31u) / 32u * 4u;
    if (row_bytes == 0) return 0;

    uint64_t need = (uint64_t)pixel_off + (uint64_t)row_bytes * (uint64_t)h;
    if (need > (uint64_t)res_size) return 0;

    if (has_mask) {
        uint32_t mask_rows = ((uint32_t)w + 31u) / 32u * 4u;
        uint64_t mask_need = need + (uint64_t)mask_rows * (uint64_t)h;
        if (mask_need > (uint64_t)res_size) has_mask = 0;
    }

    uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u;
    if (bytes == 0) return 0;
    uint32_t *px = (uint32_t *)img_alloc(bytes);
    if (!px) return 0;

    const uint8_t *pal = res + hdr;
    const uint8_t *bits = res + pixel_off;
    uint32_t mask_rows = ((uint32_t)w + 31u) / 32u * 4u;
    const uint8_t *mask = has_mask ? (bits + row_bytes * (uint32_t)h) : 0;

    /* 32 位图：先扫一遍 alpha，全 0 说明文件依赖 AND 掩码。 */
    int alpha_valid = 0;
    if (bpp == 32) {
        for (int y = 0; y < h && !alpha_valid; y++) {
            const uint8_t *row = bits + (uint32_t)(h - 1 - y) * row_bytes;
            for (int x = 0; x < w; x++) {
                if (row[x * 4 + 3] != 0) { alpha_valid = 1; break; }
            }
        }
    }

    for (int y = 0; y < h; y++) {
        /* DIB 自底向上存储；biHeight 为负时自顶向下。 */
        const uint8_t *row = (h2 < 0)
            ? bits + (uint32_t)y * row_bytes
            : bits + (uint32_t)(h - 1 - y) * row_bytes;

        for (int x = 0; x < w; x++) {
            uint32_t argb = 0;

            if (bpp == 32) {
                uint32_t b = row[x * 4 + 0];
                uint32_t g = row[x * 4 + 1];
                uint32_t r = row[x * 4 + 2];
                uint32_t a = row[x * 4 + 3];
                if (!alpha_valid) a = 255;
                argb = (a << 24) | (r << 16) | (g << 8) | b;
            } else if (bpp == 24) {
                uint32_t b = row[x * 3 + 0];
                uint32_t g = row[x * 3 + 1];
                uint32_t r = row[x * 3 + 2];
                argb = 0xFF000000u | (r << 16) | (g << 8) | b;
            } else if (bpp == 8) {
                uint32_t idx = row[x];
                const uint8_t *c = pal + idx * 4;
                argb = 0xFF000000u | ((uint32_t)c[2] << 16) |
                       ((uint32_t)c[1] << 8) | (uint32_t)c[0];
            } else if (bpp == 4) {
                uint32_t idx = (x & 1) ? (row[x / 2] & 0x0Fu) : (row[x / 2] >> 4);
                if (idx >= palette_count) idx = 0;
                const uint8_t *c = pal + idx * 4;
                argb = 0xFF000000u | ((uint32_t)c[2] << 16) |
                       ((uint32_t)c[1] << 8) | (uint32_t)c[0];
            } else {
                uint32_t idx = (row[x / 8] >> (7 - (x & 7))) & 1u;
                const uint8_t *c = pal + idx * 4;
                argb = 0xFF000000u | ((uint32_t)c[2] << 16) |
                       ((uint32_t)c[1] << 8) | (uint32_t)c[0];
            }

            /* AND 掩码决定透明：位为 1 表示该像素不绘制。 */
            if (mask) {
                const uint8_t *mrow = (h2 < 0)
                    ? mask + (uint32_t)y * mask_rows
                    : mask + (uint32_t)(h - 1 - y) * mask_rows;
                uint32_t bit = (mrow[x / 8] >> (7 - (x & 7))) & 1u;
                if (bit) argb = 0;
            }

            px[(int64_t)y * w + x] = argb;
        }
    }

    out->px = px;
    out->w = w;
    out->h = h;
    return 1;
}

int ico_decode_index(const uint8_t *data, int size, int index, ImgBitmap *out) {
    if (!out) return 0;
    out->px = 0;
    out->w = 0;
    out->h = 0;

    if (!ico_is(data, size)) return 0;
    int count = (int)ico_rd16(data + 4);
    if (index < 0 || index >= count) return 0;

    const uint8_t *e = data + 6 + index * 16;
    uint32_t bytes = ico_rd32(e + 8);
    uint32_t off = ico_rd32(e + 12);
    if (bytes == 0) return 0;
    if (off > (uint32_t)size || bytes > (uint32_t)size - off) return 0;

    const uint8_t *res = data + off;

    /* 内嵌 PNG：签名 89 50 4E 47。 */
    if (bytes >= 8 && res[0] == 0x89 && res[1] == 'P' && res[2] == 'N' &&
        res[3] == 'G' && res[4] == 0x0D && res[5] == 0x0A &&
        res[6] == 0x1A && res[7] == 0x0A) {
        return img_png_decode(res, (int)bytes, out);
    }

    return ico_decode_dib(res, (int)bytes, out);
}

int ico_decode_best(const uint8_t *data, int size, ImgBitmap *out) {
    int best = ico_best_index(data, size);
    if (best < 0) return 0;
    return ico_decode_index(data, size, best, out);
}
