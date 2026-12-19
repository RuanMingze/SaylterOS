/* ============================================================
 * slyo.c - SLYO 容器解析、校验与栅格化
 * ------------------------------------------------------------
 * 这里的实现与 tools/slyo2svg（TypeScript）逐条对应，两侧校验规则
 * 必须一致，否则会出现"工具能打包、系统说文件坏了"的分裂。任何
 * 规则改动都要同步两边。
 *
 * 为什么解析器这么严格：
 *   图标在 GUI 每帧都可能被读取，一个越界偏移就是内核崩。历史上
 *   壁纸解码曾经因为宽度为负把帧池写穿，代价是一整轮调试。这里
 *   宁可加载失败退回内置矢量图标，也不接受"看起来能用"的畸形
 *   数据。
 *
 * 为什么不做内存复制：
 *   SLYO 解析只产出指针，SVG 字节直接指向调用方缓冲。图标文件通常
 *   几 KB 到几十 KB，复制一次不算贵，但解析会被图标缓存反复调用，
 *   零拷贝能让缓存层只关心"键"而不用管生命周期。
 * ============================================================ */

#include <stdint.h>

#include "slyo.h"

/* ---------------- 基础工具 ---------------- */

static uint16_t slyo_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t slyo_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t slyo_rd64(const uint8_t *p) {
    return (uint64_t)slyo_rd32(p) | ((uint64_t)slyo_rd32(p + 4) << 32);
}

/* 失败原因：静态缓冲区，单线程 GUI 使用足够。 */
static const char *g_slyo_error = "";

static int slyo_fail(const char *reason) {
    g_slyo_error = reason;
    return 0;
}

const char *slyo_last_error(void) {
    return g_slyo_error;
}

/* 区间是否落在文件内（半开区间）。 */
static int slyo_range_ok(uint32_t start, uint32_t length, uint32_t total) {
    if (start > total) return 0;
    if (length > total - start) return 0;
    return 1;
}

/* 两个半开区间是否重叠。长度为 0 的区间视为不存在。 */
static int slyo_overlap(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    if (a1 <= a0 || b1 <= b0) return 0;
    return a0 < b1 && b0 < a1;
}

/* ---------------- CRC-32 ---------------- */

uint32_t slyo_crc32(const uint8_t *data, int len) {
    uint32_t c = 0xFFFFFFFFu;
    for (int i = 0; i < len; i++) {
        c ^= (uint32_t)data[i];
        for (int bit = 0; bit < 8; bit++) {
            if (c & 1u) c = 0xEDB88320u ^ (c >> 1);
            else        c >>= 1;
        }
    }
    return c ^ 0xFFFFFFFFu;
}

/* ---------------- 魔数 ---------------- */

int slyo_is(const uint8_t *data, int size) {
    if (!data || size < SLYO_HEADER_SIZE) return 0;
    return data[0] == SLYO_MAGIC0 && data[1] == SLYO_MAGIC1 &&
           data[2] == SLYO_MAGIC2 && data[3] == SLYO_MAGIC3;
}

/* ---------------- 解析 ---------------- */

int slyo_parse(const uint8_t *data, int size, struct SlyoInfo *out) {
    g_slyo_error = "";

    if (!data || !out) return slyo_fail("参数为空");
    if (size < SLYO_HEADER_SIZE) return slyo_fail("文件短于头部长度");
    if (!slyo_is(data, size)) return slyo_fail("魔数不是 SLYO");

    uint16_t version = slyo_rd16(data + SLYO_OFF_VERSION);
    if (version != SLYO_VERSION) return slyo_fail("不支持的版本");

    uint16_t flags = slyo_rd16(data + SLYO_OFF_FLAGS);
    if ((flags & ~(uint16_t)SLYO_FLAG_KNOWN) != 0) return slyo_fail("头部有未知标志位");

    uint32_t total = slyo_rd32(data + SLYO_OFF_TOTAL_SIZE);
    if (total != (uint32_t)size) return slyo_fail("头部声明长度与实际不符");

    if (slyo_rd64(data + SLYO_OFF_RESERVED) != 0) return slyo_fail("保留字段不为 0");

    uint32_t svg_off = slyo_rd32(data + SLYO_OFF_SVG_OFFSET);
    uint32_t svg_len = slyo_rd32(data + SLYO_OFF_SVG_LENGTH);
    uint32_t svg_crc = slyo_rd32(data + SLYO_OFF_SVG_CRC32);
    uint32_t count = slyo_rd32(data + SLYO_OFF_SIZE_COUNT);
    uint32_t table_off = slyo_rd32(data + SLYO_OFF_SIZE_TABLE);
    uint32_t name_off = slyo_rd32(data + SLYO_OFF_NAME_OFFSET);
    uint32_t name_len = slyo_rd32(data + SLYO_OFF_NAME_LENGTH);

    if (count == 0 || count > SLYO_MAX_SIZES) return slyo_fail("尺寸条目数量非法");
    if (table_off < SLYO_HEADER_SIZE) return slyo_fail("尺寸表偏移落在头部内");
    if (!slyo_range_ok(table_off, count * SLYO_SIZE_ENTRY, total)) {
        return slyo_fail("尺寸表越界");
    }

    if (svg_len == 0) return slyo_fail("SVG 载荷为空");
    if (svg_len > SLYO_MAX_SVG_BYTES) return slyo_fail("SVG 载荷超过 4MB");
    if (svg_off < SLYO_HEADER_SIZE) return slyo_fail("SVG 偏移落在头部内");
    if (!slyo_range_ok(svg_off, svg_len, total)) return slyo_fail("SVG 载荷越界");

    if (name_off != 0) {
        if (name_off < SLYO_HEADER_SIZE) return slyo_fail("图标名偏移落在头部内");
        if (name_len == 0) return slyo_fail("图标名偏移非 0 但长度为 0");
        if (name_len > SLYO_MAX_NAME_BYTES) return slyo_fail("图标名超过 255 字节");
        if (!slyo_range_ok(name_off, name_len, total)) return slyo_fail("图标名越界");
    } else if (name_len != 0) {
        return slyo_fail("图标名偏移为 0 但长度非 0");
    }

    uint32_t table_end = table_off + count * SLYO_SIZE_ENTRY;
    uint32_t svg_end = svg_off + svg_len;
    uint32_t name_end = name_off ? name_off + name_len : 0;

    if (slyo_overlap(table_off, table_end, svg_off, svg_end)) {
        return slyo_fail("尺寸表与 SVG 区间重叠");
    }
    if (name_off) {
        if (slyo_overlap(name_off, name_end, svg_off, svg_end)) {
            return slyo_fail("图标名与 SVG 区间重叠");
        }
        if (slyo_overlap(name_off, name_end, table_off, table_end)) {
            return slyo_fail("图标名与尺寸表区间重叠");
        }
    }

    /* 尺寸条目逐项校验。重复尺寸会让挑档结果依赖遍历顺序，直接拒绝。 */
    int primary = -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = data + table_off + i * SLYO_SIZE_ENTRY;
        uint16_t w = slyo_rd16(e);
        uint16_t h = slyo_rd16(e + 2);
        uint16_t sf = slyo_rd16(e + 4);
        uint16_t sr = slyo_rd16(e + 6);

        if (w < 1 || w > SLYO_MAX_DIMENSION || h < 1 || h > SLYO_MAX_DIMENSION) {
            return slyo_fail("尺寸条目超出 1..4096");
        }
        if ((sf & ~(uint16_t)SLYO_SIZE_FLAG_KNOWN) != 0) return slyo_fail("尺寸条目有未知标志位");
        if (sr != 0) return slyo_fail("尺寸条目保留字段不为 0");

        for (uint32_t k = 0; k < i; k++) {
            if (out->sizes[k].w == w && out->sizes[k].h == h) {
                return slyo_fail("尺寸条目重复");
            }
        }

        out->sizes[i].w = w;
        out->sizes[i].h = h;
        out->sizes[i].flags = sf;
        if ((sf & SLYO_SIZE_FLAG_PRIMARY) != 0 && primary < 0) primary = (int)i;
    }

    if (slyo_crc32(data + svg_off, (int)svg_len) != svg_crc) {
        return slyo_fail("SVG 载荷 CRC-32 不匹配");
    }

    out->data = data;
    out->size = size;
    out->svg = data + svg_off;
    out->svg_len = (int)svg_len;
    out->svg_crc32 = svg_crc;
    out->name = name_off ? (const char *)(data + name_off) : 0;
    out->name_len = (int)name_len;
    out->size_count = (int)count;
    out->primary_index = primary;
    return 1;
}

int slyo_verify(const uint8_t *data, int size) {
    struct SlyoInfo info;
    return slyo_parse(data, size, &info);
}

/* ---------------- 挑档 ---------------- */

int slyo_pick(const struct SlyoInfo *info, int target, struct SlyoSize *out) {
    if (!info || !out || info->size_count <= 0) return 0;
    if (target <= 0) target = 1;

    int best = -1;
    int best_side = 0;
    int largest = -1;
    int largest_side = 0;

    for (int i = 0; i < info->size_count; i++) {
        int side = info->sizes[i].w > info->sizes[i].h
                       ? (int)info->sizes[i].w : (int)info->sizes[i].h;

        /* 优先"不小于目标的最小档"：缩小比放大清晰。 */
        if (side >= target) {
            if (best < 0 || side < best_side) {
                best = i;
                best_side = side;
            }
        }
        if (largest < 0 || side > largest_side) {
            largest = i;
            largest_side = side;
        }
    }

    int pick = best >= 0 ? best : largest;
    if (pick < 0) return 0;
    *out = info->sizes[pick];
    return 1;
}

/* ---------------- 提取 ---------------- */

int slyo_extract_svg(const uint8_t *data, int size,
                     const uint8_t **svg, int *svg_len) {
    struct SlyoInfo info;
    if (!svg || !svg_len) return 0;
    if (!slyo_parse(data, size, &info)) return 0;
    *svg = info.svg;
    *svg_len = info.svg_len;
    return 1;
}

/* ---------------- 栅格化 ---------------- */

/* 最近邻缩放到目标边长。当挑档结果与目标尺寸不同时使用：
 * 图标是 48×48 而任务栏要 20×20，直接缩放比让 SVG 重新按 20
 * 栅格化更省 CPU，也更符合"尺寸白名单"的语义。 */
static int slyo_scale(const ImgBitmap *src, int target, ImgBitmap *out) {
    int tw = target;
    int th = src->h * target / src->w;
    if (th < 1) th = 1;

    if (tw == src->w && th == src->h) {
        *out = *src;
        return 1;
    }

    uint32_t bytes = (uint32_t)tw * (uint32_t)th * 4u;
    if (bytes == 0) return 0;

    uint32_t *px = (uint32_t *)img_alloc(bytes);
    if (!px) return 0;

    for (int y = 0; y < th; y++) {
        int sy = y * src->h / th;
        for (int x = 0; x < tw; x++) {
            int sx = x * src->w / tw;
            px[(int64_t)y * tw + x] = src->px[(int64_t)sy * src->w + sx];
        }
    }

    img_free(src->px);
    out->px = px;
    out->w = tw;
    out->h = th;
    return 1;
}

int slyo_decode(const uint8_t *data, int size, int target,
                uint32_t color, ImgBitmap *out) {
    if (!out) return 0;
    out->px = 0;
    out->w = 0;
    out->h = 0;

    struct SlyoInfo info;
    if (!slyo_parse(data, size, &info)) return 0;

    if (target <= 0) target = 32;
    if (target > SLYO_MAX_DIMENSION) target = SLYO_MAX_DIMENSION;

    struct SlyoSize size_entry;
    if (!slyo_pick(&info, target, &size_entry)) return 0;

    /* 解码边长取挑档结果的最大边；SVG 解码器内部会把更长的一边
     * 缩到该值，并保持 viewBox 比例。 */
    int decode_dim = size_entry.w > size_entry.h ? (int)size_entry.w : (int)size_entry.h;
    if (decode_dim < 1) decode_dim = 1;

    ImgBitmap bmp;
    bmp.px = 0;
    bmp.w = 0;
    bmp.h = 0;

    if (!img_svg_decode(info.svg, info.svg_len, decode_dim, color, &bmp)) {
        return 0;
    }

    if (bmp.w == target) {
        *out = bmp;
        return 1;
    }

    if (!slyo_scale(&bmp, target, out)) {
        img_free(bmp.px);
        return 0;
    }
    return 1;
}
