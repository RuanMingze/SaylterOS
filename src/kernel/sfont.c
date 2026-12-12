/* ============================================================
 * sfont.c - 预烘多尺寸平滑位图字体（SLYFSF01）解析与绘制
 * ------------------------------------------------------------
 * 文件布局（全部小端）：
 *
 *   offset 0    magic[8]  = "SLYFSF01"
 *   offset 8    u32 version = 1
 *   offset 12   u32 size_count
 *   offset 16   目录项[size_count]，每项 24 字节：
 *                 u32 cell_w      单元格宽（像素）
 *                 u32 cell_h      单元格高（像素）
 *                 u32 first       首个码位
 *                 u32 count       连续码位数
 *                 u32 offset      该字号数据区在文件内的偏移
 *                 u32 bytes       该字号数据区的字节数
 *   数据区      逐字形连续存放，每个字形 cell_w*cell_h 字节，
 *               每字节是覆盖率 0..255（0 = 全背景，255 = 全前景）。
 *               字形按码位升序：第一个字形对应 first，最后一个
 *               对应 first+count-1。
 *
 * 校验策略：任何一项不满足就整份拒收，绝不做"部分可用"的猜测。
 * 字体是可选资源，加载失败时内核保持原有点阵路径即可，不能因为
 * 一个字体文件把系统带崩。
 *
 * 绘制策略：
 *   - 请求尺寸与文件里的字号完全一致时直接送覆盖率掩码；
 *   - 请求尺寸不在文件里时，选面积最接近的字号做双线性重采样，
 *     逐行产出后上屏，避免为大缓冲在内核栈上分配空间；
 *   - 两种路径都先用背景色填满整格，保证覆盖旧字符。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>

#include "sfont.h"
#include "vbe.h"
#include "mem.h"
#include "debug.h"

/* ============================================================
 * SlyzFS 桥接接口
 * ------------------------------------------------------------
 * 目录项结构与 slyertype.c / faultlab.c 中的定义保持一致：
 * 桥接层把结构体指针直接交给 SlyzFS 模块填充，布局必须逐字节相同。
 * ============================================================ */

struct SfDirEntry {
    uint8_t  type;
    uint8_t  flags;
    uint16_t name_len;
    char     name[256];
    uint32_t size;
    uint32_t start_lba;
    uint32_t created_ts;
    uint32_t modified_ts;
    uint16_t mode;
    uint8_t  uid;
    uint8_t  gid;
} __attribute__((packed));

extern int   slyzfs_stat(const char *path, struct SfDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);

/* ============================================================
 * 容量与限制
 * ============================================================ */

#define SF_MAGIC_LEN      8
#define SF_HEADER_BYTES   16
#define SF_ENTRY_BYTES    24
#define SF_MAX_SIZES      8
#define SF_MAX_CELL       96          /* 单元格边长上限（像素） */
#define SF_MAX_GLYPHS     65536u      /* 单个字号的码位数量上限 */
#define SF_MAX_FILE       (8u * 1024u * 1024u)
#define SF_PATH_MAX       96
#define SF_VERSION        1u

/* ============================================================
 * 内部状态
 * ============================================================ */

typedef struct {
    uint32_t cell_w;
    uint32_t cell_h;
    uint32_t first;
    uint32_t count;
    uint32_t offset;
    uint32_t bytes;
} SfSize;

/* 整份文件常驻内核堆：字形按码位随机访问，终端逐字符绘制时
 * 不能承受每字符一次文件系统调用。 */
static uint8_t *g_blob;
static uint32_t g_blob_len;
static SfSize   g_sizes[SF_MAX_SIZES];
static int      g_size_count;
static char     g_status[64];
static char     g_path[SF_PATH_MAX];

/* ============================================================
 * 小工具
 * ============================================================ */

static uint32_t sf_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void sf_copy_str(char *dst, int cap, const char *src) {
    int i = 0;
    if (cap <= 0) return;
    if (src) {
        while (src[i] && i < cap - 1) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void sf_set_status(const char *s) {
    sf_copy_str(g_status, (int)sizeof(g_status), s);
}

/* 把无符号数按十进制写入 dst，返回写入的字符数。 */
static int sf_put_uint(char *dst, int cap, uint32_t v) {
    char tmp[12];
    int n = 0;
    int w = 0;

    if (cap <= 0) return 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (int)(v % 10u));
            v /= 10u;
        }
    }
    while (n > 0 && w < cap) dst[w++] = tmp[--n];
    return w;
}

/* 状态字符串："active (8x16,16x32,24x48,32x64)" */
static void sf_build_status(void) {
    int pos = 0;
    const char *pre = "active (";
    int cap = (int)sizeof(g_status);

    while (pre[pos] && pos < cap - 1) {
        g_status[pos] = pre[pos];
        pos++;
    }
    g_status[pos] = '\0';

    for (int i = 0; i < g_size_count && pos < cap - 14; i++) {
        if (i > 0 && pos < cap - 1) g_status[pos++] = ',';
        pos += sf_put_uint(g_status + pos, cap - 2 - pos, g_sizes[i].cell_w);
        if (pos < cap - 1) g_status[pos++] = 'x';
        pos += sf_put_uint(g_status + pos, cap - 2 - pos, g_sizes[i].cell_h);
        g_status[pos] = '\0';
    }
    if (pos < cap - 1) g_status[pos++] = ')';
    g_status[pos] = '\0';
}

/* ============================================================
 * 解析
 * ============================================================ */

static int sf_parse(uint8_t *blob, uint32_t len) {
    static const char magic[SF_MAGIC_LEN] = {
        'S', 'L', 'Y', 'F', 'S', 'F', '0', '1'
    };

    if (!blob || len < SF_HEADER_BYTES) return 0;

    for (int i = 0; i < SF_MAGIC_LEN; i++) {
        if (blob[i] != (uint8_t)magic[i]) return 0;
    }
    if (sf_rd32(blob + 8) != SF_VERSION) return 0;

    uint32_t declared = sf_rd32(blob + 12);
    if (declared == 0 || declared > SF_MAX_SIZES) return 0;

    uint32_t dir_end = SF_HEADER_BYTES + declared * SF_ENTRY_BYTES;
    if (dir_end > len) return 0;

    int kept = 0;
    for (uint32_t i = 0; i < declared; i++) {
        const uint8_t *e = blob + SF_HEADER_BYTES + i * SF_ENTRY_BYTES;
        SfSize s;

        s.cell_w = sf_rd32(e + 0);
        s.cell_h = sf_rd32(e + 4);
        s.first  = sf_rd32(e + 8);
        s.count  = sf_rd32(e + 12);
        s.offset = sf_rd32(e + 16);
        s.bytes  = sf_rd32(e + 20);

        if (s.cell_w == 0 || s.cell_w > SF_MAX_CELL) continue;
        if (s.cell_h == 0 || s.cell_h > SF_MAX_CELL) continue;
        if (s.count == 0 || s.count > SF_MAX_GLYPHS) continue;
        if (s.first > 0x10FFFFu) continue;
        if (s.first + s.count > 0x110000u) continue;

        /* 单个字号的数据量必须与目录声明严格一致：
         * 多一个字节或少一个字节都说明目录被改坏了。 */
        uint64_t need = (uint64_t)s.cell_w * (uint64_t)s.cell_h
                      * (uint64_t)s.count;
        if (need != (uint64_t)s.bytes) continue;
        if (s.offset < dir_end) continue;
        if ((uint64_t)s.offset + (uint64_t)s.bytes > (uint64_t)len) continue;

        g_sizes[kept++] = s;
    }

    g_size_count = kept;
    return kept > 0;
}

/* ============================================================
 * 加载
 * ============================================================ */

int sfont_init(const char *path) {
    if (g_blob) return 1;

    sf_copy_str(g_path, (int)sizeof(g_path),
                path ? path : SFONT_DEFAULT_PATH);

    /* 文本模式（无 VBE）没有像素可画，不做任何分配。 */
    if (!vbe_is_enabled()) {
        sf_set_status("off (text mode)");
        return 0;
    }

    struct SfDirEntry st;
    uint8_t *stp = (uint8_t *)&st;
    for (int i = 0; i < (int)sizeof(st); i++) stp[i] = 0;

    if (!slyzfs_stat(g_path, &st)) {
        sf_set_status("off (not found)");
        return 0;
    }
    if (st.size < SF_HEADER_BYTES + SF_ENTRY_BYTES ||
        st.size > SF_MAX_FILE) {
        sf_set_status("off (bad size)");
        return 0;
    }

    uint8_t *blob = (uint8_t *)kmalloc(st.size);
    if (!blob) {
        sf_set_status("off (out of memory)");
        return 0;
    }

    void *fh = slyzfs_open(g_path, "r");
    if (!fh) {
        kfree(blob);
        sf_set_status("off (open failed)");
        return 0;
    }

    uint32_t got = 0;
    while (got < st.size) {
        int n = slyzfs_read(fh, blob + got, (int)(st.size - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    slyzfs_close(fh);

    if (got != st.size) {
        kfree(blob);
        sf_set_status("off (short read)");
        return 0;
    }

    if (!sf_parse(blob, st.size)) {
        kfree(blob);
        sf_set_status("off (bad format)");
        return 0;
    }

    g_blob = blob;
    g_blob_len = st.size;
    sf_build_status();
    return 1;
}

int sfont_ready(void) {
    return g_blob != 0;
}

const char *sfont_status(void) {
    if (g_status[0] == '\0') return "uninitialized";
    return g_status;
}

int sfont_size_count(void) {
    return g_size_count;
}

uint32_t sfont_bytes(void) {
    return g_blob_len;
}

/* ============================================================
 * 查询
 * ============================================================ */

static const SfSize *sf_find(int cw, int ch) {
    for (int i = 0; i < g_size_count; i++) {
        if ((int)g_sizes[i].cell_w == cw && (int)g_sizes[i].cell_h == ch) {
            return &g_sizes[i];
        }
    }
    return 0;
}

/* 面积最接近的字号；面积相同时取高度更大的那个
 * （缩小比放大少糊，笔画更干净）。 */
static const SfSize *sf_nearest(int cw, int ch) {
    const SfSize *best = 0;
    uint32_t best_diff = 0xFFFFFFFFu;
    uint32_t want = (uint32_t)cw * (uint32_t)ch;

    for (int i = 0; i < g_size_count; i++) {
        const SfSize *s = &g_sizes[i];
        uint32_t area = s->cell_w * s->cell_h;
        uint32_t diff = (area > want) ? (area - want) : (want - area);

        if (!best || diff < best_diff ||
            (diff == best_diff && s->cell_h > best->cell_h)) {
            best = s;
            best_diff = diff;
        }
    }
    return best;
}

static const uint8_t *sf_glyph_of(const SfSize *s, uint32_t cp) {
    if (!s || !g_blob) return 0;
    if (cp < s->first || cp >= s->first + s->count) return 0;

    uint32_t index = cp - s->first;
    uint32_t cell = s->cell_w * s->cell_h;
    return g_blob + s->offset + index * cell;
}

int sfont_has_size(int cell_w, int cell_h) {
    return sf_find(cell_w, cell_h) != 0;
}

int sfont_covers(uint32_t cp) {
    for (int i = 0; i < g_size_count; i++) {
        if (cp >= g_sizes[i].first &&
            cp < g_sizes[i].first + g_sizes[i].count) {
            return 1;
        }
    }
    return 0;
}

const uint8_t *sfont_glyph(int cell_w, int cell_h, uint32_t cp) {
    return sf_glyph_of(sf_find(cell_w, cell_h), cp);
}

/* ============================================================
 * 双线性重采样
 * ------------------------------------------------------------
 * 目标像素中心映射回源栅格，坐标用 16.16 定点表示，边界夹取。
 * 只在字号与请求尺寸不一致时使用；终端 16×32 命中精确字号，
 * 走的是零计算量的直接混合路径。
 * ============================================================ */

static int32_t sf_center_fp(int dst_index, int dst_n, int src_n) {
    if (dst_n <= 0 || src_n <= 0) return 0;

    /* ((d + 0.5) * src_n / dst_n - 0.5) << 16 */
    int64_t v = ((int64_t)(2 * dst_index + 1) * (int64_t)src_n * 32768)
              / (int64_t)(2 * dst_n) - 32768;
    if (v < 0) v = 0;

    int64_t maxv = (int64_t)(src_n - 1) << 16;
    if (v > maxv) v = maxv;
    return (int32_t)v;
}

/* 生成目标字形第 dy 行（cw 字节覆盖率）。 */
static void sf_resample_row(const SfSize *s, const uint8_t *src,
                            int dy, int cw, int ch, uint8_t *row) {
    int sw = (int)s->cell_w;
    int sh = (int)s->cell_h;
    int32_t sy = sf_center_fp(dy, ch, sh);
    int y0 = sy >> 16;
    int y1 = y0 + 1;
    uint32_t fy = (uint32_t)(sy & 0xFFFF);

    if (y1 >= sh) y1 = sh - 1;

    const uint8_t *r0 = src + (uint32_t)y0 * (uint32_t)sw;
    const uint8_t *r1 = src + (uint32_t)y1 * (uint32_t)sw;

    for (int dx = 0; dx < cw; dx++) {
        int32_t sx = sf_center_fp(dx, cw, sw);
        int x0 = sx >> 16;
        int x1 = x0 + 1;
        uint32_t fx = (uint32_t)(sx & 0xFFFF);

        if (x1 >= sw) x1 = sw - 1;

        uint32_t top = ((uint32_t)r0[x0] * (65536u - fx)
                      + (uint32_t)r0[x1] * fx) >> 16;
        uint32_t bot = ((uint32_t)r1[x0] * (65536u - fx)
                      + (uint32_t)r1[x1] * fx) >> 16;
        uint32_t v = (top * (65536u - fy) + bot * fy) >> 16;

        row[dx] = (v > 255u) ? 255u : (uint8_t)v;
    }
}

/* ============================================================
 * 绘制
 * ============================================================ */

static int sf_draw(int to_fb, int x, int y, int cw, int ch,
                   uint32_t cp, uint32_t fg, uint32_t bg) {
    if (!g_blob || !vbe_is_enabled()) return 0;
    if (cw <= 0 || ch <= 0 || cw > SF_MAX_CELL || ch > SF_MAX_CELL) return 0;

    const SfSize *s = sf_find(cw, ch);
    int exact = (s != 0);
    if (!s) s = sf_nearest(cw, ch);

    const uint8_t *glyph = sf_glyph_of(s, cp);
    if (!glyph) return 0;

    /* 先用背景色铺满整格：终端是单缓冲直写，旧字符必须被覆盖。
     * 覆盖率掩码里 0 值像素不参与混合，单靠掩码清不掉底。 */
    if (to_fb) {
        vbe_fb_fill_rect((uint16_t)x, (uint16_t)y,
                         (uint16_t)cw, (uint16_t)ch, bg);
    } else {
        vbe_fill_rect((uint16_t)x, (uint16_t)y,
                      (uint16_t)cw, (uint16_t)ch, bg);
    }

    if (exact) {
        int stride = (int)s->cell_w;
        if (to_fb) {
            vbe_draw_mask_fb(x, y, cw, ch, glyph, stride, fg, bg);
        } else {
            vbe_draw_mask_buf(x, y, cw, ch, glyph, stride, fg);
        }
        return 1;
    }

    uint8_t row[SF_MAX_CELL];
    for (int dy = 0; dy < ch; dy++) {
        sf_resample_row(s, glyph, dy, cw, ch, row);
        if (to_fb) {
            vbe_draw_mask_fb(x, y + dy, cw, 1, row, cw, fg, bg);
        } else {
            vbe_draw_mask_buf(x, y + dy, cw, 1, row, cw, fg);
        }
    }
    return 1;
}

int sfont_draw_fb_px(int x, int y, int cell_w, int cell_h,
                     uint32_t cp, uint32_t fg, uint32_t bg) {
    return sf_draw(1, x, y, cell_w, cell_h, cp, fg, bg);
}

int sfont_draw_buf_px(int x, int y, int cell_w, int cell_h,
                      uint32_t cp, uint32_t fg, uint32_t bg) {
    return sf_draw(0, x, y, cell_w, cell_h, cp, fg, bg);
}
