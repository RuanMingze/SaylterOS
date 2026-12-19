/* ============================================================
 * mica.c - 材质图生成与合成（类 Windows 11 Mica）
 * ------------------------------------------------------------
 * 生成管线（只在壁纸变化时执行一次）：
 *
 *   壁纸缓存 ──降采样 1/4──► 材质图 ──横向 box blur──► 临时
 *                                   └─纵向 box blur──┘
 *                          重复 3 次（近似高斯）
 *
 * 合成管线（每次重绘执行）：
 *
 *   材质图 ──按屏幕坐标定点映射──► 与主题 tint 按 alpha 混合
 *          ──► 行缓冲 ──► vbe_blit_argb（遵守全局裁剪）
 *
 * 为什么用"降采样 + 最近邻"而不是双线性：
 *   材质图已经过 3 次半径 6（材质坐标，等于屏幕 24px）的卷积，
 *   相邻采样点的差异极小，最近邻的块状感被模糊本身掩盖；双线性
 *   会让每个像素多出 3 次插值与 3 次读取，在 60 万像素的整窗重绘
 *   上是明显的常数倍开销。清晰度损失看不出来，帧时间省一半。
 *
 * 为什么模糊半径按"材质坐标"而不是屏幕坐标：
 *   材质图分辨率是屏幕的 1/4，半径 6 在屏幕上等效 24px，与 Windows
 *   Mica 的观感接近；如果按屏幕坐标写 24，材质坐标就要 24，卷积
 *   窗口跨 49 个采样点，边缘会被过度拉平，桌面壁纸的色块边界消失，
 *   看起来像一坨灰。
 * ============================================================ */

#include <stdint.h>

#include "mica.h"
#include "vbe.h"
#include "image.h"
#include "gpu.h"
#include "clock.h"
#include "system_cfg.h"

/* 材质图降采样倍数。4 = 1920x1080 时 480x270，约 518KB。 */
#define MICA_SCALE          4

/* 卷积半径（材质坐标）与 pass 数。3 次 box blur ≈ 高斯，
 * 半径 6 的 3 次叠加等效标准差约 5 个材质像素 = 屏幕 20px。 */
#define MICA_BLUR_RADIUS    6
#define MICA_BLUR_PASSES    3

/* 高光强度：最上两行向白色靠拢的比例（0..255）。玻璃的"边缘感"
 * 全靠这条高光，太淡就等于没有——1px、alpha 30 在 1600x900 上
 * 几乎不可见，实测肉眼完全看不出材质层。 */
#define MICA_HILIGHT        52
#define MICA_HILIGHT_ROWS   2

/* 去饱和强度（0..255）。这一步是"像玻璃"和"像半透明色块"的分水岭：
 * 壁纸的橙色晚霞即使模糊了仍然高饱和，直接叠 42% 主题色会变成浑浊
 * 的橙灰；先把材质向灰度拉 47%，再叠色调，才会呈现 Windows Mica
 * 那种"雾面磨砂 + 主题色薄雾"的观感。只做一次，成本可忽略。 */
#define MICA_DESATURATE     120

/* 对比压缩强度（0..255）：把材质向中灰 128 推。
 * 深色壁纸的暗部（水面、树影）模糊后几乎全黑，直接叠主题色只会
 * 得到"另一块黑"，任务栏那种窄条完全看不出材质。向中灰推 18%
 * 之后暗部被抬亮、亮部被压暗，玻璃与背景之间出现稳定的亮度差，
 * 这才是"雾面"而不是"半透明色块"。 */
#define MICA_FLATTEN        46

/* 以下两个符号由 GUI 提供：屏幕尺寸与壁纸像素缓存。 */
extern int gW;
extern int gH;
extern const uint32_t *gui_wallpaper_pixels(int *w, int *h);

/* 串口诊断（shell.c 提供，GUI 阶段屏幕上已上锁，只能走串口）。 */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

static uint32_t *g_mat;         /* 材质图（1/4 分辨率） */
static uint32_t *g_tmp;         /* 卷积中间缓冲，与 g_mat 同尺寸 */
static int       g_mat_w;
static int       g_mat_h;
static int       g_mat_px;

static uint32_t *g_row;         /* 合成行缓冲，容量 = 屏幕宽度 */
static int       g_row_cap;

static int       g_state = MICA_STATE_OFF;
static int       g_cfg_on;
static uint32_t  g_wall_hash;   /* 已生成材质对应的壁纸指纹 */

static uint32_t  g_pixels_comp; /* 累计合成像素（诊断） */
static uint32_t  g_us_comp;     /* 累计合成耗时微秒（诊断） */

/* ---- 实测窗口：每 5 秒输出一段区间统计 ----
 * 只看累计值会被"开机那一次模糊"污染，看不出稳态帧成本；
 * 这里把每 5 秒内的合成像素、耗时与调用次数单独统计，直接给出
 * "平均每像素多少纳秒"和"每次调用合成多少像素"，是判断
 * "材质到底压不压帧"的唯一可信口径。 */
#define MICA_STAT_WINDOW_MS 5000u
static uint32_t  g_win_px;
static uint32_t  g_win_us;
static uint32_t  g_win_calls;
static uint32_t  g_win_max_us;
static uint32_t  g_stat_last_ms;

/* 材质生成（模糊）的次数与耗时：只在换壁纸时发生，必须和每帧
 * 合成成本分开报，否则会被误读成"每帧都在做 3 pass 卷积"。 */
static uint32_t  g_blur_count;
static uint32_t  g_blur_us_total;
static uint32_t  g_blur_us_last;

/* ============================================================
 * 基础工具
 * ============================================================ */

static void mica_memzero(void *dst, uint32_t bytes) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0; i < bytes; i++) p[i] = 0;
}

static inline uint32_t mica_rgb(int r, int g, int b) {
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/* 圆角矩形在行 dy 处的内缩像素数。
 * 与 ui.c 的 ui_round_inset 采用同一套 1/4 圆近似，保证材质背景与
 * 窗口边框的圆角完全重合；那边是 static，为一行几何额外开公共
 * API 不划算，这里保留一份等价实现。 */
static int mica_inset(int radius, int dy, int h) {
    if (radius <= 0) return 0;
    int off;
    if (dy < radius) {
        off = dy;
    } else if (dy >= h - radius) {
        off = h - 1 - dy;
    } else {
        return 0;
    }
    if (off < 0) off = 0;

    int yy = radius - 1 - off;
    int dx = radius;
    int r2 = radius * radius;
    while (dx > 0 && (dx - 1) * (dx - 1) + yy * yy >= r2) dx--;
    return radius - dx;
}

/* ============================================================
 * 材质图生成
 * ============================================================ */

/* 壁纸指纹：按固定步长抽样 64 个像素。壁纸切换、分辨率变化、
 * 重新解码都会改变指纹，从而触发重建；内容相同的重复调用
 * 只做 64 次读取，可以随每次重绘安全调用。 */
static uint32_t mica_wall_hash(const uint32_t *px, int w, int h) {
    uint32_t hsh = 2166136261u;
    int total = w * h;
    if (total <= 0) return 0;
    int step = total / 64;
    if (step < 1) step = 1;
    for (int i = 0; i < total; i += step) {
        hsh = (hsh ^ px[i]) * 16777619u;
    }
    hsh = (hsh ^ (uint32_t)w) * 16777619u;
    hsh = (hsh ^ (uint32_t)h) * 16777619u;
    return hsh ? hsh : 1u;
}

/* 区域平均降采样。整数除法在 dw/dh 较小时不精确，但模糊之后
 * 没人能看出半像素的采样格错位。 */
static void mica_downsample(const uint32_t *src, int sw, int sh,
                            uint32_t *dst, int dw, int dh) {
    for (int y = 0; y < dh; y++) {
        int sy0 = (int)((int64_t)y * sh / dh);
        int sy1 = (int)((int64_t)(y + 1) * sh / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;

        for (int x = 0; x < dw; x++) {
            int sx0 = (int)((int64_t)x * sw / dw);
            int sx1 = (int)((int64_t)(x + 1) * sw / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;

            uint32_t r = 0, g = 0, b = 0;
            uint32_t n = 0;
            for (int yy = sy0; yy < sy1; yy++) {
                const uint32_t *row = src + (uint32_t)yy * (uint32_t)sw;
                for (int xx = sx0; xx < sx1; xx++) {
                    uint32_t c = row[xx];
                    r += (c >> 16) & 0xFFu;
                    g += (c >> 8) & 0xFFu;
                    b += c & 0xFFu;
                    n++;
                }
            }
            if (n == 0) n = 1;
            dst[(uint32_t)y * (uint32_t)dw + (uint32_t)x] = mica_rgb(
                (int)(r / n), (int)(g / n), (int)(b / n));
        }
    }
}

/* 去饱和：向亮度灰度靠拢。与 bloom/色调分离不同，这里只动饱和度，
 * 不动明度，因此壁纸的明暗层次（云、水面反光）完整保留。 */
static void mica_desaturate(uint32_t *px, int n, int strength) {
    for (int i = 0; i < n; i++) {
        uint32_t c = px[i];
        int r = (int)((c >> 16) & 0xFFu);
        int g = (int)((c >> 8) & 0xFFu);
        int b = (int)(c & 0xFFu);
        int gray = (r * 77 + g * 151 + b * 28) >> 8;
        px[i] = mica_rgb(r + (gray - r) * strength / 255,
                         g + (gray - g) * strength / 255,
                         b + (gray - b) * strength / 255);
    }
}

/* 对比压缩：向中灰靠拢，保留明暗顺序但压缩动态范围。
 * 与去饱和配合：去饱和管"颜色不要太艳"，这里管"暗部不要太死"。 */
static void mica_flatten(uint32_t *px, int n, int strength) {
    for (int i = 0; i < n; i++) {
        uint32_t c = px[i];
        int r = (int)((c >> 16) & 0xFFu);
        int g = (int)((c >> 8) & 0xFFu);
        int b = (int)(c & 0xFFu);
        px[i] = mica_rgb(r + (128 - r) * strength / 255,
                         g + (128 - g) * strength / 255,
                         b + (128 - b) * strength / 255);
    }
}

/* 横向 box blur（滑动窗口，边缘复制）。 */
static void mica_blur_h(const uint32_t *src, uint32_t *dst,
                        int w, int h, int radius) {
    int win = radius * 2 + 1;
    for (int y = 0; y < h; y++) {
        const uint32_t *s = src + (uint32_t)y * (uint32_t)w;
        uint32_t *d = dst + (uint32_t)y * (uint32_t)w;

        uint32_t r = 0, g = 0, b = 0;
        for (int i = -radius; i <= radius; i++) {
            int xi = i;
            if (xi < 0) xi = 0;
            if (xi > w - 1) xi = w - 1;
            uint32_t c = s[xi];
            r += (c >> 16) & 0xFFu;
            g += (c >> 8) & 0xFFu;
            b += c & 0xFFu;
        }

        for (int x = 0; x < w; x++) {
            d[x] = mica_rgb((int)(r / (uint32_t)win),
                            (int)(g / (uint32_t)win),
                            (int)(b / (uint32_t)win));

            int xo = x - radius;
            int xi = x + radius + 1;
            if (xo < 0) xo = 0;
            if (xo > w - 1) xo = w - 1;
            if (xi < 0) xi = 0;
            if (xi > w - 1) xi = w - 1;

            uint32_t co = s[xo];
            uint32_t ci = s[xi];
            r += ((ci >> 16) & 0xFFu) - ((co >> 16) & 0xFFu);
            g += ((ci >> 8) & 0xFFu) - ((co >> 8) & 0xFFu);
            b += (ci & 0xFFu) - (co & 0xFFu);
        }
    }
}

/* 纵向 box blur。逐列访问，缓存局部性差，但材质图只有几十万像素，
 * 且只在换壁纸时跑一次，不值得为它做转置优化。 */
static void mica_blur_v(const uint32_t *src, uint32_t *dst,
                        int w, int h, int radius) {
    int win = radius * 2 + 1;
    for (int x = 0; x < w; x++) {
        uint32_t r = 0, g = 0, b = 0;
        for (int i = -radius; i <= radius; i++) {
            int yi = i;
            if (yi < 0) yi = 0;
            if (yi > h - 1) yi = h - 1;
            uint32_t c = src[(uint32_t)yi * (uint32_t)w + (uint32_t)x];
            r += (c >> 16) & 0xFFu;
            g += (c >> 8) & 0xFFu;
            b += c & 0xFFu;
        }

        for (int y = 0; y < h; y++) {
            dst[(uint32_t)y * (uint32_t)w + (uint32_t)x] = mica_rgb(
                (int)(r / (uint32_t)win),
                (int)(g / (uint32_t)win),
                (int)(b / (uint32_t)win));

            int yo = y - radius;
            int yi = y + radius + 1;
            if (yo < 0) yo = 0;
            if (yo > h - 1) yo = h - 1;
            if (yi < 0) yi = 0;
            if (yi > h - 1) yi = h - 1;

            uint32_t co = src[(uint32_t)yo * (uint32_t)w + (uint32_t)x];
            uint32_t ci = src[(uint32_t)yi * (uint32_t)w + (uint32_t)x];
            r += ((ci >> 16) & 0xFFu) - ((co >> 16) & 0xFFu);
            g += ((ci >> 8) & 0xFFu) - ((co >> 8) & 0xFFu);
            b += (ci & 0xFFu) - (co & 0xFFu);
        }
    }
}

/* 释放材质图与中间缓冲，只保留行缓冲（它是按屏幕宽度分配的，
 * 重新启用时不需要重算）。 */
static void mica_drop_textures(void) {
    if (g_mat) {
        image_free_buffer(g_mat);
        g_mat = 0;
    }
    if (g_tmp) {
        image_free_buffer(g_tmp);
        g_tmp = 0;
    }
    g_mat_w = 0;
    g_mat_h = 0;
    g_mat_px = 0;
    g_wall_hash = 0;
}

static void mica_drop_all(void) {
    mica_drop_textures();
    if (g_row) {
        image_free_buffer(g_row);
        g_row = 0;
    }
    g_row_cap = 0;
}

/* 按当前屏幕尺寸分配材质图；尺寸变化（分辨率切换）时重建。 */
static int mica_ensure_textures(int dw, int dh) {
    if (g_mat && g_mat_w == dw && g_mat_h == dh) return 1;

    mica_drop_textures();

    if (dw < 8 || dh < 8) return 0;
    uint32_t px = (uint32_t)dw * (uint32_t)dh;
    /* 两次分配是 2×518KB（1080p），走帧池不进内核堆；失败就回退
     * 纯色 UI，绝不为了特效把启动流程搞挂。 */
    g_mat = (uint32_t *)image_alloc_buffer(px * 4u);
    if (!g_mat) return 0;
    g_tmp = (uint32_t *)image_alloc_buffer(px * 4u);
    if (!g_tmp) {
        image_free_buffer(g_mat);
        g_mat = 0;
        return 0;
    }
    mica_memzero(g_mat, px * 4u);
    mica_memzero(g_tmp, px * 4u);
    g_mat_w = dw;
    g_mat_h = dh;
    g_mat_px = (int)px;
    return 1;
}

static int mica_ensure_row(void) {
    int need = gW > 0 ? gW : 1;
    if (g_row && g_row_cap >= need) return 1;
    if (g_row) {
        image_free_buffer(g_row);
        g_row = 0;
        g_row_cap = 0;
    }
    g_row = (uint32_t *)image_alloc_buffer((uint32_t)need * 4u);
    if (!g_row) return 0;
    g_row_cap = need;
    return 1;
}

/* 生成材质图。返回 1 成功。 */
static int mica_build(void) {
    int sw = 0;
    int sh = 0;
    const uint32_t *wall = gui_wallpaper_pixels(&sw, &sh);
    if (!wall || sw <= 0 || sh <= 0 || gW <= 0 || gH <= 0) {
        g_state = MICA_STATE_NO_WALL;
        return 0;
    }

    int dw = (gW + MICA_SCALE - 1) / MICA_SCALE;
    int dh = (gH + MICA_SCALE - 1) / MICA_SCALE;
    if (!mica_ensure_textures(dw, dh)) {
        g_state = MICA_STATE_NO_MEM;
        return 0;
    }
    if (!mica_ensure_row()) {
        mica_drop_textures();
        g_state = MICA_STATE_NO_MEM;
        return 0;
    }

    mica_downsample(wall, sw, sh, g_mat, g_mat_w, g_mat_h);

    uint32_t bt0 = clock_us();

    /* 先抽掉饱和度再卷积：如果在卷积后做，模糊过的边缘会被重新
     * 拉出彩色晕圈；先做则颜色差异在模糊阶段自然摊平。 */
    mica_desaturate(g_mat, g_mat_px, MICA_DESATURATE);

    for (int p = 0; p < MICA_BLUR_PASSES; p++) {
        mica_blur_h(g_mat, g_tmp, g_mat_w, g_mat_h, MICA_BLUR_RADIUS);
        mica_blur_v(g_tmp, g_mat, g_mat_w, g_mat_h, MICA_BLUR_RADIUS);
    }

    /* 卷积后再压对比：模糊已经把细节摊平，此时只调整动态范围，
     * 不会破坏边缘；放在模糊前会让大块色域的边界在卷积后重新变得
     * 突兀。 */
    mica_flatten(g_mat, g_mat_px, MICA_FLATTEN);

    g_blur_us_last = clock_us() - bt0;
    g_blur_count++;
    g_blur_us_total += g_blur_us_last;

    g_wall_hash = mica_wall_hash(wall, sw, sh);
    g_state = MICA_STATE_READY;
    kserial_puts("[MICA] texture ready ");
    kserial_dec32((uint32_t)g_mat_w);
    kserial_puts("x");
    kserial_dec32((uint32_t)g_mat_h);
    kserial_puts("\r\n");
    return 1;
}

/* ============================================================
 * 对外接口
 * ============================================================ */

void mica_init(void) {
    g_cfg_on = system_cfg_mica() ? 1 : 0;

    if (!g_cfg_on) {
        g_state = MICA_STATE_OFF;
        kserial_puts("[MICA] disabled by config (mica=off)\r\n");
        return;
    }
    if (!gpu_ready()) {
        /* 用户的验收条件：GPU 不可用就禁用材质，回退纯色 UI。
         * 不在这里分配任何缓冲，省下的内存留给字体与页缓存。 */
        g_state = MICA_STATE_NO_GPU;
        kserial_puts("[MICA] disabled: GPU backend not ready\r\n");
        return;
    }

    if (!mica_ensure_row()) {
        g_state = MICA_STATE_NO_MEM;
        kserial_puts("[MICA] disabled: no memory for row buffer\r\n");
        return;
    }

    /* 材质图等第一张壁纸就位后由 mica_refresh 生成。 */
    g_state = MICA_STATE_NO_WALL;
    kserial_puts("[MICA] enabled, waiting for wallpaper\r\n");
}

int mica_available(void) {
    return g_state == MICA_STATE_READY ? 1 : 0;
}

int mica_state(void) {
    return g_state;
}

int mica_enabled_config(void) {
    return g_cfg_on;
}

/* 应用配置变化。设置应用改完 cfg 后由 mica_refresh 检测到，
 * 不需要跨模块直接调用。 */
static void mica_apply_config(int on) {
    g_cfg_on = on ? 1 : 0;
    if (!g_cfg_on) {
        mica_drop_all();
        g_state = MICA_STATE_OFF;
        kserial_puts("[MICA] disabled by config (mica=off)\r\n");
        return;
    }
    if (!gpu_ready()) {
        mica_drop_all();
        g_state = MICA_STATE_NO_GPU;
        kserial_puts("[MICA] disabled: GPU backend not ready\r\n");
        return;
    }
    g_state = MICA_STATE_NO_WALL;
    kserial_puts("[MICA] enabled by config\r\n");
}

void mica_set_enabled(int on) {
    mica_apply_config(on ? 1 : 0);
    if (g_cfg_on) mica_refresh();
}

void mica_refresh(void) {
    /* 配置可能被设置应用在运行期改动（cfg.set / sysreg），这里
     * 每帧都比对一次；读的是内存里的 g_mica，成本可以忽略。 */
    int want = system_cfg_mica() ? 1 : 0;
    if (want != g_cfg_on) mica_apply_config(want);

    if (g_state == MICA_STATE_OFF || g_state == MICA_STATE_NO_GPU) return;

    int sw = 0;
    int sh = 0;
    const uint32_t *wall = gui_wallpaper_pixels(&sw, &sh);
    if (!wall || sw <= 0 || sh <= 0) {
        if (g_state == MICA_STATE_READY) mica_drop_textures();
        g_state = MICA_STATE_NO_WALL;
        return;
    }

    if (g_state == MICA_STATE_READY) {
        uint32_t hsh = mica_wall_hash(wall, sw, sh);
        if (hsh == g_wall_hash) return;
    }

    (void)mica_build();
}

/* 按 alpha 把 tint 混到材质色 m 上。alpha 越大越接近 tint。 */
static inline uint32_t mica_blend(uint32_t m, uint32_t t, uint32_t a) {
    int mr = (int)((m >> 16) & 0xFFu);
    int mg = (int)((m >> 8) & 0xFFu);
    int mb = (int)(m & 0xFFu);
    int tr = (int)((t >> 16) & 0xFFu);
    int tg = (int)((t >> 8) & 0xFFu);
    int tb = (int)(t & 0xFFu);
    return mica_rgb(mr + (int)(((int64_t)(tr - mr) * (int)a) >> 8),
                    mg + (int)(((int64_t)(tg - mg) * (int)a) >> 8),
                    mb + (int)(((int64_t)(tb - mb) * (int)a) >> 8));
}

void mica_fill_round(ui_rect r, int radius, uint32_t tint, uint8_t alpha) {
    if (g_state != MICA_STATE_READY) return;
    if (!g_row || g_mat_w <= 0 || g_mat_h <= 0) return;
    if (r.w <= 0 || r.h <= 0 || gW <= 0 || gH <= 0) return;
    if (radius > r.w / 2) radius = r.w / 2;
    if (radius > r.h / 2) radius = r.h / 2;

    uint32_t t0 = clock_us();

    /* 与全局裁剪求交：局部重绘时窗口可能只露出一角，材质只需
     * 合成那一角。裁剪由 vbe 维护，这里读取即可。 */
    int cx0 = 0, cy0 = 0, cx1 = gW, cy1 = gH;
    if (vbe_clip_active()) {
        int cx = 0, cy = 0, cw = 0, ch = 0;
        vbe_get_clip(&cx, &cy, &cw, &ch);
        cx0 = cx; cy0 = cy; cx1 = cx + cw; cy1 = cy + ch;
    }

    int y0 = r.y;
    int y1 = r.y + r.h;
    if (y0 < cy0) y0 = cy0;
    if (y1 > cy1) y1 = cy1;
    if (y1 <= y0) return;

    /* 屏幕坐标 → 材质坐标的定点步长（16.16）。 */
    int step_x = (g_mat_w << 16) / gW;

    for (int y = y0; y < y1; y++) {
        int dy = y - r.y;
        int inset = mica_inset(radius, dy, r.h);
        int xs = r.x + inset;
        int xe = r.x + r.w - inset;
        if (xs < cx0) xs = cx0;
        if (xe > cx1) xe = cx1;
        if (xe <= xs) continue;

        int my = (int)((int64_t)y * g_mat_h / gH);
        if (my < 0) my = 0;
        if (my > g_mat_h - 1) my = g_mat_h - 1;
        const uint32_t *mrow = g_mat + (uint32_t)my * (uint32_t)g_mat_w;

        int n = xe - xs;
        if (n > g_row_cap) n = g_row_cap;
        if (n <= 0) continue;

        int mx_fx = xs * step_x;
        int hilight = ((y - r.y) < MICA_HILIGHT_ROWS) ? 1 : 0;
        uint32_t *out = g_row;

        for (int i = 0; i < n; i++) {
            int mx = mx_fx >> 16;
            if (mx < 0) mx = 0;
            if (mx > g_mat_w - 1) mx = g_mat_w - 1;
            mx_fx += step_x;

            uint32_t c = mica_blend(mrow[mx], tint, alpha);
            if (hilight) c = mica_blend(c, 0xFFFFFFu, MICA_HILIGHT);
            out[i] = c;
        }

        vbe_blit_argb(out, n, xs, y, n, 1);
        g_pixels_comp += (uint32_t)n;
        g_win_px += (uint32_t)n;
    }

    uint32_t spent = clock_us() - t0;
    g_us_comp += spent;
    g_win_us += spent;
    g_win_calls++;
    if (spent > g_win_max_us) g_win_max_us = spent;

    /* 每 5 秒输出一段区间实测：分别是"本区间合成像素 / 合成耗时 /
     * 调用次数 / 单次最坏耗时"，以及材质生成的次数与耗时。
     * 这两组数字必须分开看：blur 只在换壁纸时执行一次，合成才是
     * 每帧成本；把它们混在一起会得出"材质每帧都在卷积"的错误结论。 */
    uint32_t now = clock_ms();
    if (g_stat_last_ms == 0) g_stat_last_ms = now;
    if (now - g_stat_last_ms >= MICA_STAT_WINDOW_MS) {
        g_stat_last_ms = now;
        kserial_puts("[MICA] 5s px=");
        kserial_dec32(g_win_px);
        kserial_puts(" us=");
        kserial_dec32(g_win_us);
        kserial_puts(" calls=");
        kserial_dec32(g_win_calls);
        kserial_puts(" worst_us=");
        kserial_dec32(g_win_max_us);
        kserial_puts(" ns/px=");
        kserial_dec32(g_win_px ? (g_win_us * 1000u / g_win_px) : 0u);
        kserial_puts(" blur_n=");
        kserial_dec32(g_blur_count);
        kserial_puts(" blur_us=");
        kserial_dec32(g_blur_us_total);
        kserial_puts("\r\n");

        g_win_px = 0;
        g_win_us = 0;
        g_win_calls = 0;
        g_win_max_us = 0;
    }
}

void mica_get_stats(int *mat_w, int *mat_h,
                    uint32_t *pixels, uint32_t *us_total) {
    if (mat_w) *mat_w = g_mat_w;
    if (mat_h) *mat_h = g_mat_h;
    if (pixels) *pixels = g_pixels_comp;
    if (us_total) *us_total = g_us_comp;
}
