/* ============================================================
 * icon.c - 图标资源缓存与绘制实现
 * ------------------------------------------------------------
 * 缓存键设计成 "来源@尺寸"：
 *   - 文件来源：路径本身（"system\\icons\\files.slyo"）；
 *   - 内嵌来源：调用方给的自定义键（"embed:calc3.slyz:3"）。
 *
 * 为什么把尺寸并进键里：同一张 SVG 在任务栏要 20px、桌面要 48px。
 * 若只按路径缓存，后请求的尺寸会复用先解码的像素，再缩放一次，
 * 小图标放大就糊。按尺寸分开缓存，每个尺寸都得到精确栅格化结果。
 *
 * 内存：像素走 img_alloc（帧池优先），缓存预算 6MB，按最久未用
 * 淘汰。图标通常 20×20 到 64×64，一个图标几十 KB，预算足够放
 * 上百个，实际很少触发淘汰。
 * ============================================================ */

#include <stdint.h>

#include "icon.h"
#include "slyo.h"
#include "ico.h"
#include "imgcodec.h"
#include "vbe.h"
#include "mem.h"

/* ============================================================
 * SlyzFS 接口
 * ============================================================ */

#pragma pack(push, 1)
struct IconDirEntry {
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
};
#pragma pack(pop)

extern int   slyzfs_stat(const char *path, struct IconDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);

extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

/* ============================================================
 * 缓存
 * ============================================================ */

#define ICON_CACHE_MAX      48
#define ICON_CACHE_BUDGET   (6u * 1024u * 1024u)
#define ICON_KEY_MAX        112
#define ICON_FILE_MAX       (4u * 1024u * 1024u)
#define ICON_MAX_DIM        512

struct IconEntry {
    int      used;
    char     key[ICON_KEY_MAX];
    ImgBitmap bmp;
    uint32_t bytes;
    uint32_t stamp;
};

static struct IconEntry g_icons[ICON_CACHE_MAX];
static uint32_t g_icon_stamp = 1;
static uint32_t g_icon_total = 0;

static int icon_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int icon_strcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void icon_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void icon_key_build(char *out, int cap, const char *base, int size,
                           uint32_t tint) {
    int i = 0;
    if (cap <= 0) return;
    while (base && base[i] && i < cap - 16) {
        out[i] = base[i];
        i++;
    }
    out[i++] = '@';
    char digits[12];
    int n = 0;
    uint32_t v = size > 0 ? (uint32_t)size : 0;
    if (v == 0) {
        digits[n++] = '0';
    } else {
        char rev[12];
        int r = 0;
        while (v > 0 && r < (int)sizeof(rev)) {
            rev[r++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        while (r > 0) digits[n++] = rev[--r];
    }
    for (int k = 0; k < n && i < cap - 1; k++) out[i++] = digits[k];

    /* 只有单色来源需要把 tint 并进缓存键；彩色来源不受 tint 影响，
     * 键里带颜色会让同一张 PNG 被缓存多份。 */
    if (tint != 0 && tint != 0xFFFFFFFFu) {
        static const char hex[] = "0123456789ABCDEF";
        if (i < cap - 8) out[i++] = '#';
        for (int shift = 20; shift >= 0 && i < cap - 1; shift -= 4) {
            out[i++] = hex[(tint >> shift) & 0xFu];
        }
    }
    out[i] = '\0';
}

static void icon_entry_release(struct IconEntry *e) {
    if (e->bmp.px) {
        img_free(e->bmp.px);
        e->bmp.px = 0;
    }
    if (e->bytes <= g_icon_total) {
        g_icon_total -= e->bytes;
    } else {
        g_icon_total = 0;
    }
    e->bytes = 0;
    e->bmp.w = 0;
    e->bmp.h = 0;
    e->used = 0;
    e->key[0] = '\0';
    e->stamp = 0;
}

static int icon_find(const char *key) {
    for (int i = 0; i < ICON_CACHE_MAX; i++) {
        if (g_icons[i].used && icon_strcmp(g_icons[i].key, key) == 0) return i;
    }
    return -1;
}

/* ============================================================
 * 格式判定
 * ============================================================ */

static int icon_detect(const uint8_t *d, int n) {
    if (n >= 48 && d[0] == 'S' && d[1] == 'L' && d[2] == 'Y' && d[3] == 'O') {
        return ICON_FMT_SLYO;
    }
    if (n >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G' &&
        d[4] == 0x0D && d[5] == 0x0A && d[6] == 0x1A && d[7] == 0x0A) {
        return ICON_FMT_PNG;
    }
    if (n >= 22 && d[0] == 0 && d[1] == 0 && (d[2] == 1 || d[2] == 2) && d[3] == 0) {
        return ICON_FMT_ICO;
    }
    int limit = n < 1024 ? n : 1024;
    for (int i = 0; i + 3 < limit; i++) {
        if (d[i] == '<' && d[i + 1] == 's' && d[i + 2] == 'v' && d[i + 3] == 'g') {
            return ICON_FMT_SVG;
        }
    }
    return 0;
}

/* ============================================================
 * 缩放与绘制
 * ============================================================ */

/* 把位图等比缩放到最长边 = target，返回新位图；调用方负责释放。 */
static int icon_scale_fit(const ImgBitmap *src, int target, ImgBitmap *out) {
    if (!src->px || src->w <= 0 || src->h <= 0 || target <= 0) return 0;

    int tw, th;
    if (src->w >= src->h) {
        tw = target;
        th = (int)((int64_t)src->h * target / src->w);
    } else {
        th = target;
        tw = (int)((int64_t)src->w * target / src->h);
    }
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;

    if (tw == src->w && th == src->h) {
        *out = *src;
        return 1;
    }

    uint32_t bytes = (uint32_t)tw * (uint32_t)th * 4u;
    uint32_t *px = (uint32_t *)img_alloc(bytes);
    if (!px) return 0;

    for (int y = 0; y < th; y++) {
        int sy = (int)((int64_t)y * src->h / th);
        if (sy >= src->h) sy = src->h - 1;
        const uint32_t *srow = src->px + (int64_t)sy * src->w;
        uint32_t *drow = px + (int64_t)y * tw;
        for (int x = 0; x < tw; x++) {
            int sx = (int)((int64_t)x * src->w / tw);
            if (sx >= src->w) sx = src->w - 1;
            drow[x] = srow[sx];
        }
    }

    img_free(src->px);
    out->px = px;
    out->w = tw;
    out->h = th;
    return 1;
}

static void icon_put_px(int x, int y, uint32_t argb) {
    uint32_t a = argb >> 24;
    if (a == 0) return;
    if (a == 255) {
        vbe_put_pixel((uint16_t)x, (uint16_t)y, argb & 0x00FFFFFFu);
        return;
    }

    uint32_t dst = vbe_get_pixel((uint16_t)x, (uint16_t)y);
    uint32_t ia = 255u - a;
    uint32_t r = (((argb >> 16) & 0xFFu) * a + ((dst >> 16) & 0xFFu) * ia) / 255u;
    uint32_t g = (((argb >> 8) & 0xFFu) * a + ((dst >> 8) & 0xFFu) * ia) / 255u;
    uint32_t b = ((argb & 0xFFu) * a + (dst & 0xFFu) * ia) / 255u;
    vbe_put_pixel((uint16_t)x, (uint16_t)y, (r << 16) | (g << 8) | b);
}

void icon_draw(int handle, int x, int y, int size) {
    if (handle < 0 || handle >= ICON_CACHE_MAX || size <= 0) return;
    struct IconEntry *e = &g_icons[handle];
    if (!e->used || !e->bmp.px) return;

    int iw = e->bmp.w;
    int ih = e->bmp.h;
    if (iw <= 0 || ih <= 0) return;

    int dw, dh;
    if (iw >= ih) {
        dw = size;
        dh = (int)((int64_t)ih * size / iw);
    } else {
        dh = size;
        dw = (int)((int64_t)iw * size / ih);
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;

    int ox = x + (size - dw) / 2;
    int oy = y + (size - dh) / 2;

    int cx = 0, cy = 0, cw = 0, ch = 0;
    vbe_get_clip(&cx, &cy, &cw, &ch);

    int dx0 = 0, dy0 = 0, dx1 = dw, dy1 = dh;
    if (ox >= cx + cw || ox + dw <= cx || oy >= cy + ch || oy + dh <= cy) return;
    if (ox + dx0 < cx) dx0 = cx - ox;
    if (oy + dy0 < cy) dy0 = cy - oy;
    if (ox + dx1 > cx + cw) dx1 = cx + cw - ox;
    if (oy + dy1 > cy + ch) dy1 = cy + ch - oy;
    if (dx0 >= dx1 || dy0 >= dy1) return;

    for (int dy = dy0; dy < dy1; dy++) {
        int sy = (int)((int64_t)dy * ih / dh);
        if (sy >= ih) sy = ih - 1;
        const uint32_t *srow = e->bmp.px + (int64_t)sy * iw;
        for (int dx = dx0; dx < dx1; dx++) {
            int sx = (int)((int64_t)dx * iw / dw);
            if (sx >= iw) sx = iw - 1;
            icon_put_px(ox + dx, oy + dy, srow[sx]);
        }
    }
}

/* ============================================================
 * 解码
 * ============================================================ */

/* 把内存数据解码成位图。format 为 ICON_FMT_AUTO 时自动判定。 */
static int icon_decode_memory(const uint8_t *data, int len, int format,
                              int size, uint32_t tint, ImgBitmap *out) {
    out->px = 0;
    out->w = 0;
    out->h = 0;

    if (!data || len <= 0) return 0;

    int fmt = icon_detect(data, len);
    if (format != ICON_FMT_AUTO && format != fmt) {
        /* 调用方声明与实际不符时以实际为准：文件扩展名不可信。 */
        if (fmt == 0) return 0;
        format = fmt;
    } else if (format == ICON_FMT_AUTO) {
        format = fmt;
    }

    /* 单色来源必须有前景色；未指定时用白色。 */
    uint32_t ink = (tint == 0) ? 0xFFFFFFFFu : tint;

    ImgBitmap bmp;
    bmp.px = 0;
    bmp.w = 0;
    bmp.h = 0;

    if (format == ICON_FMT_SLYO) {
        /* SLYO 自己会按尺寸白名单挑档并栅格化，输出已经是目标尺寸。 */
        if (!slyo_decode(data, len, size, ink, &bmp)) return 0;
        *out = bmp;
        return 1;
    }

    if (format == ICON_FMT_PNG) {
        if (!img_png_decode(data, len, &bmp)) return 0;
    } else if (format == ICON_FMT_ICO) {
        if (!ico_decode_best(data, len, &bmp)) return 0;
    } else if (format == ICON_FMT_SVG) {
        if (!img_svg_decode(data, len, size, ink, &bmp)) return 0;
    } else {
        return 0;
    }

    if (!bmp.px || bmp.w <= 0 || bmp.h <= 0) {
        if (bmp.px) img_free(bmp.px);
        return 0;
    }

    if (bmp.w > ICON_MAX_DIM || bmp.h > ICON_MAX_DIM) {
        ImgBitmap small;
        if (!icon_scale_fit(&bmp, size, &small)) {
            img_free(bmp.px);
            return 0;
        }
        bmp = small;
    } else if (bmp.w != size && bmp.h != size) {
        ImgBitmap scaled;
        if (!icon_scale_fit(&bmp, size, &scaled)) {
            img_free(bmp.px);
            return 0;
        }
        bmp = scaled;
    }

    *out = bmp;
    return 1;
}

/* 把解码结果写入缓存，返回句柄。 */
static int icon_store(const char *key, ImgBitmap *bmp) {
    uint32_t bytes = (uint32_t)bmp->w * (uint32_t)bmp->h * 4u;
    if (bytes == 0) return ICON_NONE;

    int slot = -1;
    for (int i = 0; i < ICON_CACHE_MAX; i++) {
        if (!g_icons[i].used) {
            slot = i;
            break;
        }
    }

    while (slot < 0 || g_icon_total + bytes > ICON_CACHE_BUDGET) {
        int before = -1;
        uint32_t best = 0xFFFFFFFFu;
        for (int i = 0; i < ICON_CACHE_MAX; i++) {
            if (!g_icons[i].used) continue;
            if (g_icons[i].stamp < best) {
                best = g_icons[i].stamp;
                before = i;
            }
        }
        if (before < 0) {
            /* 全部是空闲槽却仍放不下：说明单张就超过预算。 */
            img_free(bmp->px);
            bmp->px = 0;
            return ICON_NONE;
        }
        icon_entry_release(&g_icons[before]);
        if (slot < 0) {
            for (int i = 0; i < ICON_CACHE_MAX; i++) {
                if (!g_icons[i].used) {
                    slot = i;
                    break;
                }
            }
        }
    }

    struct IconEntry *e = &g_icons[slot];
    e->used = 1;
    icon_copy(e->key, key, ICON_KEY_MAX);
    e->bmp = *bmp;
    e->bytes = bytes;
    e->stamp = g_icon_stamp++;
    g_icon_total += bytes;

    return slot;
}

int icon_from_memory(const char *key, const uint8_t *data, int len,
                     int format, int size, uint32_t tint) {
    if (!key || !key[0] || !data || len <= 0) return ICON_NONE;
    if (size <= 0) size = 32;
    if (size > ICON_MAX_DIM) size = ICON_MAX_DIM;

    char cache_key[ICON_KEY_MAX];
    icon_key_build(cache_key, ICON_KEY_MAX, key, size, tint);

    int found = icon_find(cache_key);
    if (found >= 0) {
        g_icons[found].stamp = g_icon_stamp++;
        return found;
    }

    ImgBitmap bmp;
    if (!icon_decode_memory(data, len, format, size, tint, &bmp)) {
        kserial_puts("[ICON] decode failed: ");
        kserial_puts(key);
        kserial_puts(" len=");
        kserial_dec32((uint32_t)len);
        kserial_puts("\r\n");
        return ICON_NONE;
    }

    int handle = icon_store(cache_key, &bmp);
    if (handle == ICON_NONE) return ICON_NONE;
    return handle;
}

int icon_from_file(const char *path, int size, uint32_t tint) {
    if (!path || !path[0]) return ICON_NONE;
    if (size <= 0) size = 32;
    if (size > ICON_MAX_DIM) size = ICON_MAX_DIM;

    char cache_key[ICON_KEY_MAX];
    icon_key_build(cache_key, ICON_KEY_MAX, path, size, tint);

    int found = icon_find(cache_key);
    if (found >= 0) {
        g_icons[found].stamp = g_icon_stamp++;
        return found;
    }

    struct IconDirEntry ent;
    if (!slyzfs_stat(path, &ent)) return ICON_NONE;
    if (ent.type == 0x02) return ICON_NONE;
    if (ent.size < 4 || ent.size > ICON_FILE_MAX) return ICON_NONE;

    int len = (int)ent.size;
    uint8_t *data = (uint8_t *)img_alloc((uint32_t)len);
    if (!data) return ICON_NONE;

    void *fh = slyzfs_open(path, "r");
    if (!fh) {
        img_free(data);
        return ICON_NONE;
    }
    int got = 0;
    while (got < len) {
        int n = slyzfs_read(fh, data + got, len - got);
        if (n <= 0) break;
        got += n;
    }
    slyzfs_close(fh);

    if (got != len) {
        img_free(data);
        return ICON_NONE;
    }

    ImgBitmap bmp;
    int ok = icon_decode_memory(data, len, ICON_FMT_AUTO, size, tint, &bmp);
    img_free(data);
    if (!ok) return ICON_NONE;

    return icon_store(cache_key, &bmp);
}

int icon_width(int handle) {
    if (handle < 0 || handle >= ICON_CACHE_MAX || !g_icons[handle].used) return 0;
    return g_icons[handle].bmp.w;
}

int icon_height(int handle) {
    if (handle < 0 || handle >= ICON_CACHE_MAX || !g_icons[handle].used) return 0;
    return g_icons[handle].bmp.h;
}

void icon_forget(const char *key) {
    if (!key) return;
    int klen = icon_strlen(key);
    for (int i = 0; i < ICON_CACHE_MAX; i++) {
        if (!g_icons[i].used) continue;
        if (icon_strcmp(g_icons[i].key, key) == 0) {
            icon_entry_release(&g_icons[i]);
            continue;
        }
        /* 键是 "key@size"，前缀匹配后紧跟 '@' 才删除。 */
        int match = 1;
        for (int k = 0; k < klen; k++) {
            if (g_icons[i].key[k] != key[k]) { match = 0; break; }
        }
        if (match && g_icons[i].key[klen] == '@') {
            icon_entry_release(&g_icons[i]);
        }
    }
}

void icon_cache_clear(void) {
    for (int i = 0; i < ICON_CACHE_MAX; i++) {
        if (g_icons[i].used) icon_entry_release(&g_icons[i]);
    }
    g_icon_total = 0;
}

uint32_t icon_cache_bytes(void) {
    return g_icon_total;
}
