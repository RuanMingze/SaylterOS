/* ============================================================
 * html_layout.c - 盒模型布局引擎（CSS 子集）
 * ------------------------------------------------------------
 * 目标：把 ruanftrix.cn 这类 Tailwind 站点排出与 Chrome 接近的
 * 几何结果（主要区块坐标误差 < 10px），而不是"可读的文字页面"。
 *
 * 实现范围：
 *   1. CSS 解析：普通规则、@media (min-width/max-width)、变量 var()；
 *      选择器支持 tag / .class / #id / * 及其组合、后代与子代；
 *      伪类、伪元素、属性选择器不参与静态布局，直接跳过。
 *   2. 盒模型：width/height/min/max、margin/padding、border、
 *      border-radius、background-color、color、font-size/line-height、
 *      font-weight、text-align、gap、position:absolute 的 left/top。
 *   3. 布局：block 文档流、行内文字流（真实字体 advance）、
 *      flex row/column（justify/align/gap/flex-grow）、
 *      grid（等宽列 + gap）、绝对定位。
 *   4. 绘制：背景与圆角、任意字号文字（slyertype）、远程图片。
 *
 * 不含：动画/过渡、变换、阴影（不影响坐标）、z-index 堆叠上下文
 * （页面静态布局不依赖）、伪元素生成内容。
 * ============================================================ */

#include <stdint.h>
#include "html_layout.h"
#include "js_internal.h"
#include "vbe.h"
#include "ui.h"
#include "image.h"
#include "net.h"
#include "slyertype.h"
#include "unicode.h"
#include "mem.h"

#define LX_UNSET      (-999999)
#define LX_AUTO       (-999998)

/* Tailwind 生成的样式表动辄上千条规则（103KB 的站点 CSS 就有 2000+
 * 条），上限太小会把后面的工具类全部丢掉，页面等于没有样式。 */
#define LX_MAX_RULES  4096
#define LX_MAX_VARS   192
#define LX_CSS_MAX    (192 * 1024)
#define LX_MAX_IMG    8
#define LX_IMG_BYTES  (768 * 1024)

enum {
    LX_INLINE = 0,
    LX_BLOCK,
    LX_FLEX,
    LX_GRID,
    LX_INLINE_BLOCK,
    LX_NONE
};

enum {
    LX_JUSTIFY_START = 0,
    LX_JUSTIFY_CENTER,
    LX_JUSTIFY_END,
    LX_JUSTIFY_BETWEEN,
    LX_JUSTIFY_AROUND
};

enum {
    LX_ALIGN_STRETCH = 0,
    LX_ALIGN_START,
    LX_ALIGN_CENTER,
    LX_ALIGN_END
};

struct LxStyle {
    int display;
    int pos;              /* 0 static, 1 relative, 2 absolute, 3 fixed */
    int flex_dir;         /* 0 row, 1 column */
    int justify;
    int align;
    int wrap;
    int grow;
    int shrink;
    int font_px;
    int line_px;
    int bold;
    int color;
    int bg;
    int radius;
    int border_w;
    int border_c;
    int pad[4];
    int mar[4];
    int w;      int w_pct;
    int h;      int h_pct;
    int min_w;  int max_w;
    int gap;
    int grid_cols;
    int text_align;       /* 0 left, 1 center, 2 right */
    int left;   int right;
    int top;    int bottom;
    int pos_flags;        /* bit0 left, bit1 right, bit2 top, bit3 bottom 已显式给出 */
    int box_sizing;       /* 0 = content-box, 1 = border-box */
    int line_mul;         /* line-height 无单位倍数 ×100；LX_UNSET 表示未设置 */
    int basis;            /* flex-basis：0 = auto，>0 像素，<0 百分比取绝对值 */
    int shadow;           /* box-shadow 模糊半径（像素），0 = 无 */
    int shadow_c;         /* box-shadow 颜色 */
    int grad_top;         /* 背景渐变顶色；LX_UNSET = 无渐变 */
    int grad_bot;         /* 背景渐变底色 */
    int grid_min;         /* repeat(auto-fit,minmax(N,1fr)) 的最小列宽 */
    int grid_auto;        /* 1 = 列数按容器宽度自动计算 */
};

struct LxRule {
    char sel[96];
    int  spec;
    struct LxStyle d;
};

struct LxVar {
    char name[48];
    char value[64];
};

static struct LxRule *g_rules;
static int  g_rule_count;
static int  g_rule_cap;
static int  g_rule_overflow;

/* 规则表按页分配：Tailwind 的样式表有 2000+ 条规则，静态数组会
 * 把内核 BSS 顶过 24MB 帧池边界。这里一次性向堆申请，失败时退回
 * 一个较小的容量，保证极端情况下仍能出页面。 */
static int lx_rules_ensure(void) {
    if (g_rules && g_rule_cap >= LX_MAX_RULES) return 1;

    int cap = LX_MAX_RULES;
    struct LxRule *p = (struct LxRule *)kmalloc_tag(
        (uint32_t)cap * (uint32_t)sizeof(struct LxRule), "lxcsa");
    if (!p) {
        cap = 512;
        p = (struct LxRule *)kmalloc_tag(
            (uint32_t)cap * (uint32_t)sizeof(struct LxRule), "lxcsa");
        if (!p) return 0;
    }
    g_rules = p;
    g_rule_cap = cap;
    return 1;
}

static struct LxVar g_vars[LX_MAX_VARS];
static int  g_var_count;

static char g_css[LX_CSS_MAX];
static int  g_css_len;

static char g_base_url[512];

/* 视口尺寸：@media 求值与 vh/vw 单位换算都依赖它。
 * 必须在 CSS 解析之前设置，否则 rem/vh 类声明会算错。 */
static int g_media_w = 1600;
static int g_media_h = 900;

/* 主题：站点在 <html class="dark"> 上切换深浅色变量。
 * 变量收集阶段用它决定 .dark / .light 作用域的变量是否生效。 */
static int g_theme_dark = 1;

/* 布局期间的视口参数（绘制时由 render 设置）。 */
static int g_vx, g_vy, g_vw, g_vh, g_scroll, g_draw;
static int g_content_h;

/* ============================================================
 * 基础工具
 * ============================================================ */

static int lx_slen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void lx_scopy(char *dst, const char *src, int cap) {
    int i = 0;
    if (!dst || cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int lx_seq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int lx_prefix(const char *s, const char *p) {
    while (*p) {
        if (*s++ != *p++) return 0;
    }
    return 1;
}

static char lx_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c;
}

static int lx_isspace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static int lx_strcaseeq(const char *a, const char *b) {
    while (*a && *b) {
        if (lx_lower(*a) != lx_lower(*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* 解析十进制整数（可带符号）。返回消耗的字符数。 */
static int lx_int(const char *s, int *out) {
    int i = 0;
    int neg = 0;
    if (s[i] == '-') { neg = 1; i++; }
    else if (s[i] == '+') i++;
    int v = 0;
    int any = 0;
    while (s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        i++;
        any = 1;
    }
    if (!any) return 0;
    *out = neg ? -v : v;
    return i;
}

/* 解析像素数值：支持 px / rem / em / vh / vw / % / 无单位。
 * 返回值：0 = 无有效数字；1 = 绝对像素；2 = 百分比。 */
static int lx_length(const char *s, int *px, int *pct) {
    int i = 0;
    int v = 0;
    int frac = 0;
    int scale = 1;
    int neg = 0;

    if (s[i] == '-') { neg = 1; i++; }

    while (s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        i++;
    }
    if (s[i] == '.') {
        i++;
        while (s[i] >= '0' && s[i] <= '9') {
            frac = frac * 10 + (s[i] - '0');
            scale *= 10;
            i++;
        }
    }
    if (i == 0) return 0;
    if (scale > 1) v = v + (frac * 100) / scale;

    if (neg) v = -v;

    if (s[i] == '%') {
        *pct = v;
        return 2;
    }
    if (s[i] == 'p' && s[i + 1] == 'x') {
        *px = v;
        return 1;
    }
    if (s[i] == 'r' && s[i + 1] == 'e' && s[i + 2] == 'm') {
        *px = v * 16;
        return 1;
    }
    if (s[i] == 'e' && s[i + 1] == 'm') {
        *px = v * 16;
        return 1;
    }
    if (s[i] == 'v' && s[i + 1] == 'h') {
        *px = (v * g_media_h) / 100;
        return 1;
    }
    if (s[i] == 'v' && s[i + 1] == 'w') {
        *px = (v * g_media_w) / 100;
        return 1;
    }
    /* 无单位：line-height 这类数字，按原值返回 */
    *px = v;
    return 1;
}

/* 解析十进制数字并保留两位小数（返回 ×100 的整数）。
 * line-height 的 1.5 / 1.25 / 2 这类无单位倍数必须精确，不能截断成整数。
 * 返回消耗的字符数，0 表示没有数字。 */
static int lx_number100(const char *s, int *out) {
    int i = 0;
    int v = 0;
    int frac = 0;
    int scale = 1;
    int neg = 0;

    while (s[i] == ' ') i++;
    if (s[i] == '-') { neg = 1; i++; }
    else if (s[i] == '+') i++;
    while (s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        i++;
    }
    if (s[i] == '.') {
        i++;
        while (s[i] >= '0' && s[i] <= '9' && scale < 1000) {
            frac = frac * 10 + (s[i] - '0');
            scale *= 10;
            i++;
        }
        v = v * 100 + frac * 100 / scale;
    } else {
        v *= 100;
    }
    if (neg) v = -v;
    if (out) *out = v;
    return i;
}

/* 解析一个 CSS 数值 token（可带 %），返回消耗的字符数。
 * 只取整数部分：hsl 的角度/百分比在这个精度下已经足够。 */
static int lx_token_num(const char *s, int *out, int *is_pct) {
    int i = 0;
    int v = 0;
    int neg = 0;

    while (s[i] == ' ' || s[i] == ',') i++;
    if (s[i] == '-') { neg = 1; i++; }
    while (s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        i++;
    }
    if (s[i] == '.') {
        i++;
        while (s[i] >= '0' && s[i] <= '9') i++;
    }
    if (neg) v = -v;
    if (out) *out = v;
    if (is_pct) *is_pct = (s[i] == '%');
    if (s[i] == '%') i++;
    while (s[i] == ' ' || s[i] == ',') i++;
    return i;
}

/* 整数平方根（牛顿迭代）：圆角内缩量与渐变几何都用得上，不引入浮点。 */
static int lx_isqrt(int v) {
    if (v <= 0) return 0;
    int x = v;
    int y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + v / x) / 2;
    }
    return x;
}

/* 在字符串里查找一个单词（大小写不敏感），返回下标；找不到返回 -1。 */
static int lx_find_word(const char *s, const char *w) {
    int wn = lx_slen(w);
    if (wn <= 0) return -1;
    for (int i = 0; s[i]; i++) {
        int k = 0;
        while (k < wn && s[i + k] && lx_lower(s[i + k]) == w[k]) k++;
        if (k == wn) return i;
    }
    return -1;
}

/* HSL -> RGB。h 是角度（0..360），s/l 是百分比（0..100）。
 * 采用 CSS Color 4 的标准算法，全程整数定点，避免浮点运算。 */
static int lx_hsl_rgb(int h, int s, int l) {
    if (h < 0) h = (h % 360 + 360) % 360;
    h = h % 360;
    if (s < 0) s = 0;
    if (s > 100) s = 100;
    if (l < 0) l = 0;
    if (l > 100) l = 100;

    int s1000 = s * 10;
    int l1000 = l * 10;

    /* C = (1 - |2L - 1|) * S */
    int twice = 2 * l1000 - 1000;
    if (twice < 0) twice = -twice;
    int c = (1000 - twice) * s1000 / 1000;

    /* X = C * (1 - |(H/60) mod 2 - 1|) */
    int h10 = h * 10;
    int seg = h10 / 600;
    int rem = h10 % 1200;
    int dist = rem - 600;
    if (dist < 0) dist = -dist;
    int x = c * (600 - dist) / 600;

    int rp;
    int gp;
    int bp;
    switch (seg) {
        case 0:  rp = c; gp = x; bp = 0; break;
        case 1:  rp = x; gp = c; bp = 0; break;
        case 2:  rp = 0; gp = c; bp = x; break;
        case 3:  rp = 0; gp = x; bp = c; break;
        case 4:  rp = x; gp = 0; bp = c; break;
        default: rp = c; gp = 0; bp = x; break;
    }

    int m = l1000 - c / 2;
    int r = m + rp;
    int g = m + gp;
    int b = m + bp;
    if (r < 0) r = 0;
    if (r > 1000) r = 1000;
    if (g < 0) g = 0;
    if (g > 1000) g = 1000;
    if (b < 0) b = 0;
    if (b > 1000) b = 1000;
    return ((r * 255 / 1000) << 16) | ((g * 255 / 1000) << 8) | (b * 255 / 1000);
}

/* 识别 hsl()/hsla()、以及 Tailwind / shadcn 里常见的裸三元组
 * "30 10% 7%"（变量值是裸三元组，使用时写成 hsl(var(--background))）。
 * 返回 -1 表示不是这类颜色。 */
static int lx_hsl_value(const char *s) {
    const char *p = s;
    int h = 0;
    int sv = 0;
    int lv = 0;
    int pct_h = 0;
    int pct_s = 0;
    int pct_l = 0;
    int used;

    if (lx_prefix(s, "hsl")) {
        while (*p && *p != '(') p++;
        if (*p != '(') return -1;
        p++;
    }

    used = lx_token_num(p, &h, &pct_h);
    if (used <= 0) return -1;
    p += used;
    used = lx_token_num(p, &sv, &pct_s);
    if (used <= 0) return -1;
    p += used;
    used = lx_token_num(p, &lv, &pct_l);
    if (used <= 0) return -1;
    p += used;

    /* 裸三元组必须有百分比标记，否则无法与普通数值序列区分 */
    if (!lx_prefix(s, "hsl") && !pct_s && !pct_l) return -1;
    (void)pct_h;

    return lx_hsl_rgb(h, sv, lv);
}

/* 颜色：#rgb / #rrggbb / rgb()/rgba() / hsl()/hsla() / 裸三元组 / 常用名。
 * 返回 -1 表示不认识，-2 表示透明。 */
static int lx_color(const char *s) {
    if (!s || !s[0]) return -1;
    if (s[0] == '#') {
        int v = 0;
        int n = 0;
        for (int i = 1; s[i] && n < 6; i++) {
            char c = s[i];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;
            v = v * 16 + d;
            n++;
        }
        if (n == 3) {
            int r = (v >> 8) & 0xF;
            int g = (v >> 4) & 0xF;
            int b = v & 0xF;
            return (r * 17) << 16 | (g * 17) << 8 | (b * 17);
        }
        if (n == 6) return v & 0xFFFFFF;
        return -1;
    }
    if (lx_prefix(s, "rgb")) {
        const char *p = s;
        while (*p && *p != '(') p++;
        if (*p == '(') p++;
        int vals[4] = { 0, 0, 0, 255 };
        for (int k = 0; k < 4 && *p; k++) {
            while (*p == ' ' || *p == ',') p++;
            if (*p == ')') break;
            int used = lx_int(p, &vals[k]);
            if (used <= 0) break;
            p += used;
        }
        return (vals[0] & 0xFF) << 16 | (vals[1] & 0xFF) << 8 | (vals[2] & 0xFF);
    }
    if (lx_prefix(s, "hsl")) {
        int c = lx_hsl_value(s);
        if (c >= 0) return c;
        return -1;
    }
    if (lx_strcaseeq(s, "white")) return 0xFFFFFF;
    if (lx_strcaseeq(s, "black")) return 0x000000;
    if (lx_strcaseeq(s, "red")) return 0xFF0000;
    if (lx_strcaseeq(s, "green")) return 0x008000;
    if (lx_strcaseeq(s, "blue")) return 0x0000FF;
    if (lx_strcaseeq(s, "gray") || lx_strcaseeq(s, "grey")) return 0x808080;
    if (lx_strcaseeq(s, "transparent")) return -2;

    /* 变量展开后可能直接是裸三元组 "30 10% 7%" */
    {
        int c = lx_hsl_value(s);
        if (c >= 0) return c;
    }
    return -1;
}

/* ============================================================
 * CSS 解析
 * ============================================================ */

/* 从 linear-gradient(...) 等渐变函数里取出首尾颜色。
 * 命中返回 1 并写 *top/*bot；否则返回 0。 */
static int lx_gradient_colors(const char *v, int *top, int *bot) {
    int idx = lx_find_word(v, "gradient");
    if (idx < 0) return 0;

    const char *p = v + idx;
    while (*p && *p != '(') p++;
    if (*p != '(') return 0;
    p++;

    int first = -1;
    int last = -1;
    int n = 0;

    while (*p && n < 8) {
        while (*p == ' ' || *p == ',' || *p == '/') p++;
        if (!*p || *p == ')') break;

        int c = -1;
        if (*p == '#') {
            char tok[16];
            int tn = 0;
            while (*p && *p != ' ' && *p != ',' && *p != ')' && tn < 15) {
                tok[tn++] = *p++;
            }
            tok[tn] = '\0';
            c = lx_color(tok);
        } else if (lx_prefix(p, "rgb") || lx_prefix(p, "hsl")) {
            char tok[64];
            int tn = 0;
            int depth = 0;
            while (*p && tn < 63) {
                if (*p == '(') depth++;
                if (*p == ')') {
                    if (depth <= 1) { tok[tn++] = *p++; break; }
                    depth--;
                }
                if (depth == 0 && (*p == ' ' || *p == ',')) break;
                tok[tn++] = *p++;
            }
            tok[tn] = '\0';
            c = lx_color(tok);
        } else {
            /* transparent / 角度 / 色标位置：跳过这个 token */
            while (*p && *p != ',' && *p != ')' && *p != ' ') p++;
            continue;
        }

        if (c >= 0) {
            if (first < 0) first = c;
            last = c;
            n++;
        }
    }

    if (first < 0) return 0;
    *top = first;
    *bot = last;
    return 1;
}

/* 从 box-shadow 里取模糊半径（所有长度里的最大值）与第一个颜色。
 * 命中返回 1。阴影不影响坐标，但决定"看起来是不是同一张页面"。 */
static int lx_shadow_value(const char *v, int *blur, int *color) {
    if (lx_prefix(v, "none")) return 0;

    int best = 0;
    int col = LX_UNSET;
    const char *p = v;

    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;

        if (*p == '#') {
            char tok[16];
            int tn = 0;
            while (*p && *p != ' ' && *p != ',' && tn < 15) tok[tn++] = *p++;
            tok[tn] = '\0';
            int c = lx_color(tok);
            if (c >= 0 && col == LX_UNSET) col = c;
            continue;
        }
        if (lx_prefix(p, "rgb") || lx_prefix(p, "hsl")) {
            char tok[64];
            int tn = 0;
            int depth = 0;
            while (*p && tn < 63) {
                if (*p == '(') depth++;
                if (*p == ')') {
                    if (depth <= 1) { tok[tn++] = *p++; break; }
                    depth--;
                }
                if (depth == 0 && (*p == ' ' || *p == ',')) break;
                tok[tn++] = *p++;
            }
            tok[tn] = '\0';
            int c = lx_color(tok);
            if (c >= 0 && col == LX_UNSET) col = c;
            continue;
        }

        int px = 0;
        int pct = 0;
        int used = lx_length(p, &px, &pct);
        if (used > 0) {
            p += used;
            if (px > best) best = px;
            while (*p && *p != ' ' && *p != ',') p++;
            continue;
        }
        while (*p && *p != ' ' && *p != ',') p++;
    }

    if (best <= 0) return 0;
    *blur = best;
    *color = (col == LX_UNSET) ? 0x000000 : col;
    return 1;
}

static void lx_style_unset(struct LxStyle *s) {
    s->display = LX_UNSET;
    s->pos = LX_UNSET;
    s->flex_dir = LX_UNSET;
    s->justify = LX_UNSET;
    s->align = LX_UNSET;
    s->wrap = LX_UNSET;
    s->grow = LX_UNSET;
    s->shrink = LX_UNSET;
    s->font_px = LX_UNSET;
    s->line_px = LX_UNSET;
    s->bold = LX_UNSET;
    s->color = LX_UNSET;
    s->bg = LX_UNSET;
    s->radius = LX_UNSET;
    s->border_w = LX_UNSET;
    s->border_c = LX_UNSET;
    for (int i = 0; i < 4; i++) {
        s->pad[i] = LX_UNSET;
        s->mar[i] = LX_UNSET;
    }
    s->w = LX_UNSET;
    s->w_pct = LX_UNSET;
    s->h = LX_UNSET;
    s->h_pct = LX_UNSET;
    s->min_w = LX_UNSET;
    s->max_w = LX_UNSET;
    s->gap = LX_UNSET;
    s->grid_cols = LX_UNSET;
    s->text_align = LX_UNSET;
    s->left = LX_UNSET;
    s->right = LX_UNSET;
    s->top = LX_UNSET;
    s->bottom = LX_UNSET;
    s->pos_flags = 0;
    s->box_sizing = LX_UNSET;
    s->line_mul = LX_UNSET;
    s->basis = 0;
    s->shadow = LX_UNSET;
    s->shadow_c = LX_UNSET;
    s->grad_top = LX_UNSET;
    s->grad_bot = LX_UNSET;
    s->grid_min = LX_UNSET;
    s->grid_auto = LX_UNSET;
}

static int lx_style_has_layout(const struct LxStyle *s) {
    if (s->display != LX_UNSET || s->pos != LX_UNSET) return 1;
    if (s->flex_dir != LX_UNSET || s->justify != LX_UNSET) return 1;
    if (s->align != LX_UNSET || s->wrap != LX_UNSET) return 1;
    if (s->grow != LX_UNSET || s->shrink != LX_UNSET) return 1;
    if (s->font_px != LX_UNSET || s->line_px != LX_UNSET) return 1;
    if (s->bold != LX_UNSET || s->color != LX_UNSET || s->bg != LX_UNSET) return 1;
    if (s->radius != LX_UNSET || s->border_w != LX_UNSET) return 1;
    for (int i = 0; i < 4; i++) {
        if (s->pad[i] != LX_UNSET || s->mar[i] != LX_UNSET) return 1;
    }
    if (s->w != LX_UNSET || s->w_pct != LX_UNSET) return 1;
    if (s->h != LX_UNSET || s->h_pct != LX_UNSET) return 1;
    if (s->min_w != LX_UNSET || s->max_w != LX_UNSET) return 1;
    if (s->gap != LX_UNSET || s->grid_cols != LX_UNSET) return 1;
    if (s->text_align != LX_UNSET) return 1;
    if (s->left != LX_UNSET || s->right != LX_UNSET ||
        s->top != LX_UNSET || s->bottom != LX_UNSET) return 1;
    if (s->box_sizing != LX_UNSET || s->line_mul != LX_UNSET) return 1;
    if (s->basis != 0 || s->shadow != LX_UNSET) return 1;
    if (s->grad_top != LX_UNSET || s->grid_min != LX_UNSET) return 1;
    if (s->grid_auto != LX_UNSET) return 1;
    return 0;
}

/* 变量替换：把 var(--x) 换成变量表里的值，原地写入 out。 */
static void lx_expand_vars(const char *in, char *out, int cap) {
    int o = 0;
    int i = 0;
    while (in[i] && o < cap - 1) {
        if (in[i] == 'v' && in[i + 1] == 'a' && in[i + 2] == 'r' &&
            in[i + 3] == '(') {
            int j = i + 4;
            while (in[j] == ' ') j++;
            char name[48];
            int n = 0;
            while (in[j] && in[j] != ')' && in[j] != ',' && n < 47) {
                name[n++] = in[j++];
            }
            name[n] = '\0';
            while (in[j] && in[j] != ')') j++;
            if (in[j] == ')') j++;

            const char *val = 0;
            for (int k = 0; k < g_var_count; k++) {
                if (lx_seq(g_vars[k].name, name)) { val = g_vars[k].value; break; }
            }
            if (val) {
                while (*val && o < cap - 1) out[o++] = *val++;
            }
            i = j;
            continue;
        }
        out[o++] = in[i++];
    }
    out[o] = '\0';
}

static int lx_clamp(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* 应用一条声明。prop 已小写化并去空白。 */
static void lx_apply_decl(const char *prop, const char *val, struct LxStyle *s) {
    char tmp[256];
    lx_expand_vars(val, tmp, (int)sizeof(tmp));
    const char *v = tmp;
    while (*v == ' ') v++;

    int px = 0;
    int pct = 0;

    if (lx_seq(prop, "display")) {
        if (lx_prefix(v, "none")) s->display = LX_NONE;
        else if (lx_prefix(v, "flex")) s->display = LX_FLEX;
        else if (lx_prefix(v, "grid")) s->display = LX_GRID;
        else if (lx_prefix(v, "inline-flex")) s->display = LX_FLEX;
        else if (lx_prefix(v, "inline-block")) s->display = LX_INLINE_BLOCK;
        else if (lx_prefix(v, "inline")) s->display = LX_INLINE;
        else if (lx_prefix(v, "block")) s->display = LX_BLOCK;
        return;
    }
    if (lx_seq(prop, "position")) {
        if (lx_prefix(v, "absolute")) s->pos = 2;
        else if (lx_prefix(v, "fixed") || lx_prefix(v, "sticky")) s->pos = 3;
        else if (lx_prefix(v, "relative")) s->pos = 1;
        else s->pos = 0;
        return;
    }
    if (lx_seq(prop, "box-sizing")) {
        s->box_sizing = lx_prefix(v, "border-box") ? 1 : 0;
        return;
    }
    if (lx_seq(prop, "flex-direction")) {
        s->flex_dir = lx_prefix(v, "column") ? 1 : 0;
        return;
    }
    if (lx_seq(prop, "flex-wrap")) {
        s->wrap = lx_prefix(v, "wrap") ? 1 : 0;
        return;
    }
    if (lx_seq(prop, "justify-content")) {
        if (lx_prefix(v, "center")) s->justify = LX_JUSTIFY_CENTER;
        else if (lx_prefix(v, "flex-end")) s->justify = LX_JUSTIFY_END;
        else if (lx_prefix(v, "end")) s->justify = LX_JUSTIFY_END;
        else if (lx_prefix(v, "space-between")) s->justify = LX_JUSTIFY_BETWEEN;
        else if (lx_prefix(v, "space-around")) s->justify = LX_JUSTIFY_AROUND;
        else s->justify = LX_JUSTIFY_START;
        return;
    }
    if (lx_seq(prop, "align-items")) {
        if (lx_prefix(v, "center")) s->align = LX_ALIGN_CENTER;
        else if (lx_prefix(v, "flex-end")) s->align = LX_ALIGN_END;
        else if (lx_prefix(v, "end")) s->align = LX_ALIGN_END;
        else if (lx_prefix(v, "flex-start")) s->align = LX_ALIGN_START;
        else if (lx_prefix(v, "start")) s->align = LX_ALIGN_START;
        else s->align = LX_ALIGN_STRETCH;
        return;
    }
    if (lx_seq(prop, "flex-grow") || lx_seq(prop, "flex")) {
        int k = 0;
        if (lx_int(v, &k) > 0) s->grow = k;
        return;
    }
    if (lx_seq(prop, "flex-shrink")) {
        int k = 0;
        if (lx_int(v, &k) > 0) s->shrink = k;
        return;
    }
    if (lx_seq(prop, "flex-basis")) {
        if (lx_prefix(v, "auto")) {
            s->basis = 0;
        } else {
            int t = lx_length(v, &px, &pct);
            if (t == 1) s->basis = px;
            else if (t == 2) s->basis = -pct;   /* 负数表示百分比 */
        }
        return;
    }
    if (lx_seq(prop, "font-size")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) s->font_px = lx_clamp(px, 6, 160);
        return;
    }
    if (lx_seq(prop, "line-height")) {
        /* 无单位是倍数、带 % 是相对字号、带 px/rem 是绝对值。
         * 倍数必须保留小数（1.5 / 1.25），否则行高会被截成 1 倍。 */
        if (lx_prefix(v, "normal")) {
            s->line_mul = 120;
            s->line_px = LX_UNSET;
            return;
        }
        int v100 = 0;
        int used = lx_number100(v, &v100);
        if (used <= 0) return;
        char unit = v[used];
        if (unit == '%') {
            /* line-height:150% 的语义是 1.5 倍字号，但 lx_number100
             * 已经把 150 存成 15000，必须再除 100 才是倍数。 */
            s->line_mul = v100 / 100;
            s->line_px = LX_UNSET;
        } else if (unit == 'p' || unit == 'r' || unit == 'e') {
            int t = lx_length(v, &px, &pct);
            if (t == 1) {
                s->line_px = px;
                s->line_mul = LX_UNSET;
            }
        } else {
            s->line_mul = v100;
            s->line_px = LX_UNSET;
        }
        return;
    }
    if (lx_seq(prop, "font-weight")) {
        if (lx_prefix(v, "bold") || lx_prefix(v, "700") || lx_prefix(v, "600") ||
            lx_prefix(v, "800") || lx_prefix(v, "900")) {
            s->bold = 1;
        } else if (lx_prefix(v, "normal") || lx_prefix(v, "400")) {
            s->bold = 0;
        }
        return;
    }
    if (lx_seq(prop, "color")) {
        int c = lx_color(v);
        if (c >= 0) s->color = c;
        return;
    }
    if (lx_seq(prop, "background-color")) {
        int c = lx_color(v);
        if (c >= 0) s->bg = c;
        else if (c == -2) s->bg = -2;
        return;
    }
    if (lx_seq(prop, "background-image")) {
        int top = 0;
        int bot = 0;
        if (lx_gradient_colors(v, &top, &bot)) {
            s->grad_top = top;
            s->grad_bot = bot;
        }
        return;
    }
    if (lx_seq(prop, "background")) {
        int top = 0;
        int bot = 0;
        if (lx_gradient_colors(v, &top, &bot)) {
            s->grad_top = top;
            s->grad_bot = bot;
        }
        int c = lx_color(v);
        if (c >= 0) s->bg = c;
        else if (c == -2) s->bg = -2;
        return;
    }
    if (lx_seq(prop, "box-shadow")) {
        int blur = 0;
        int color = 0;
        if (lx_shadow_value(v, &blur, &color)) {
            s->shadow = lx_clamp(blur, 0, 80);
            s->shadow_c = color;
        } else {
            s->shadow = 0;
            s->shadow_c = LX_UNSET;
        }
        return;
    }
    if (lx_seq(prop, "border-radius")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) s->radius = lx_clamp(px, 0, 200);
        return;
    }
    if (lx_seq(prop, "border-width") || lx_seq(prop, "border")) {
        if (lx_seq(prop, "border")) {
            int t = lx_length(v, &px, &pct);
            if (t == 1) s->border_w = lx_clamp(px, 0, 20);
            const char *sp = v;
            while (*sp && *sp != ' ') sp++;
            while (*sp == ' ') sp++;
            int c = lx_color(sp);
            if (c >= 0) s->border_c = c;
        } else {
            int t = lx_length(v, &px, &pct);
            if (t == 1) s->border_w = lx_clamp(px, 0, 20);
        }
        return;
    }
    if (lx_seq(prop, "border-color")) {
        int c = lx_color(v);
        if (c >= 0) s->border_c = c;
        return;
    }
    if (lx_seq(prop, "padding")) {
        int a[4] = { 0, 0, 0, 0 };
        int n = 0;
        const char *p = v;
        while (n < 4 && *p) {
            int q = 0;
            int t = lx_length(p, &a[n], &q);
            if (t == 0) break;
            n++;
            while (*p && *p != ' ') p++;
            while (*p == ' ') p++;
        }
        if (n == 1) { s->pad[0] = s->pad[1] = s->pad[2] = s->pad[3] = a[0]; }
        else if (n == 2) { s->pad[0] = s->pad[2] = a[0]; s->pad[1] = s->pad[3] = a[1]; }
        else if (n == 3) { s->pad[0] = a[0]; s->pad[1] = s->pad[3] = a[1]; s->pad[2] = a[2]; }
        else if (n == 4) { s->pad[0] = a[0]; s->pad[1] = a[1]; s->pad[2] = a[2]; s->pad[3] = a[3]; }
        return;
    }
    if (lx_seq(prop, "margin")) {
        /* margin 允许 auto：容器居中（mx-auto）完全依赖它 */
        int a[4] = { 0, 0, 0, 0 };
        int n = 0;
        const char *p = v;
        while (n < 4 && *p) {
            while (*p == ' ') p++;
            if (!*p) break;
            if (lx_prefix(p, "auto")) {
                a[n++] = LX_AUTO;
                p += 4;
                continue;
            }
            int q = 0;
            int t = lx_length(p, &a[n], &q);
            if (t == 0) break;
            n++;
            while (*p && *p != ' ') p++;
        }
        if (n == 1) { s->mar[0] = s->mar[1] = s->mar[2] = s->mar[3] = a[0]; }
        else if (n == 2) { s->mar[0] = s->mar[2] = a[0]; s->mar[1] = s->mar[3] = a[1]; }
        else if (n == 3) { s->mar[0] = a[0]; s->mar[1] = s->mar[3] = a[1]; s->mar[2] = a[2]; }
        else if (n == 4) { s->mar[0] = a[0]; s->mar[1] = a[1]; s->mar[2] = a[2]; s->mar[3] = a[3]; }
        return;
    }
    {
        static const char *names[4] = { "padding-top", "padding-right",
                                        "padding-bottom", "padding-left" };
        for (int i = 0; i < 4; i++) {
            if (lx_seq(prop, names[i])) {
                int t = lx_length(v, &px, &pct);
                if (t == 1) s->pad[i] = lx_clamp(px, 0, 400);
                return;
            }
        }
        static const char *mnames[4] = { "margin-top", "margin-right",
                                         "margin-bottom", "margin-left" };
        for (int i = 0; i < 4; i++) {
            if (lx_seq(prop, mnames[i])) {
                if (lx_prefix(v, "auto")) {
                    s->mar[i] = LX_AUTO;
                    return;
                }
                int t = lx_length(v, &px, &pct);
                if (t == 1) s->mar[i] = lx_clamp(px, -400, 400);
                return;
            }
        }
    }
    if (lx_seq(prop, "width")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) { s->w = lx_clamp(px, 0, 4000); s->w_pct = LX_UNSET; }
        else if (t == 2) { s->w_pct = lx_clamp(pct, 0, 200); }
        return;
    }
    if (lx_seq(prop, "height")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) { s->h = lx_clamp(px, 0, 4000); s->h_pct = LX_UNSET; }
        else if (t == 2) { s->h_pct = lx_clamp(pct, 0, 200); }
        return;
    }
    if (lx_seq(prop, "min-width")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) s->min_w = lx_clamp(px, 0, 4000);
        return;
    }
    if (lx_seq(prop, "max-width")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) s->max_w = lx_clamp(px, 0, 4000);
        return;
    }
    if (lx_seq(prop, "gap") || lx_seq(prop, "column-gap")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) s->gap = lx_clamp(px, 0, 200);
        return;
    }
    if (lx_seq(prop, "grid-template-columns")) {
        /* 支持 repeat(N, ...)、repeat(auto-fit/auto-fill, minmax(Npx,1fr))
         * 以及空格分隔的列列表（只统计列数）。 */
        if (lx_prefix(v, "repeat(")) {
            const char *p = v + 7;
            while (*p == ' ') p++;
            if (lx_prefix(p, "auto-fit") || lx_prefix(p, "auto-fill")) {
                s->grid_auto = 1;
                while (*p && *p != ',') p++;
                if (*p == ',') p++;
                while (*p == ' ') p++;
                int minw = 0;
                int q = 0;
                if (lx_prefix(p, "minmax")) {
                    const char *m = p + 6;
                    while (*m == ' ') m++;
                    int t = lx_length(m, &minw, &q);
                    if (t == 2) minw = minw * 16 / 10;
                } else {
                    int t = lx_length(p, &minw, &q);
                    if (t == 2) minw = minw * 16 / 10;
                }
                if (minw <= 0) minw = 200;
                s->grid_min = lx_clamp(minw, 40, 1200);
                s->grid_cols = 1;
            } else {
                int k = 0;
                int used = lx_int(p, &k);
                if (used > 0 && k > 0) {
                    s->grid_cols = lx_clamp(k, 1, 12);
                    s->grid_auto = 0;
                }
            }
        } else {
            int n = 0;
            const char *p = v;
            while (*p) {
                while (*p == ' ') p++;
                if (!*p) break;
                while (*p && *p != ' ') p++;
                n++;
            }
            if (n > 0) {
                s->grid_cols = lx_clamp(n, 1, 12);
                s->grid_auto = 0;
            }
        }
        return;
    }
    if (lx_seq(prop, "text-align")) {
        if (lx_prefix(v, "center")) s->text_align = 1;
        else if (lx_prefix(v, "right")) s->text_align = 2;
        else s->text_align = 0;
        return;
    }
    if (lx_seq(prop, "left")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) { s->left = px; s->pos_flags |= 1; }
        else if (t == 2) { s->left = (g_media_w * pct) / 100; s->pos_flags |= 1; }
        return;
    }
    if (lx_seq(prop, "right")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) { s->right = px; s->pos_flags |= 2; }
        else if (t == 2) { s->right = (g_media_w * pct) / 100; s->pos_flags |= 2; }
        return;
    }
    if (lx_seq(prop, "top")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) { s->top = px; s->pos_flags |= 4; }
        else if (t == 2) { s->top = (g_media_h * pct) / 100; s->pos_flags |= 4; }
        return;
    }
    if (lx_seq(prop, "bottom")) {
        int t = lx_length(v, &px, &pct);
        if (t == 1) { s->bottom = px; s->pos_flags |= 8; }
        else if (t == 2) { s->bottom = (g_media_h * pct) / 100; s->pos_flags |= 8; }
        return;
    }
}

/* 解析一段 "prop: value; prop2: value2" 声明块。 */
static void lx_parse_decls(const char *s, int n, struct LxStyle *out, int *flags) {
    int i = 0;

    while (i < n) {
        while (i < n && (lx_isspace(s[i]) || s[i] == ';')) i++;
        if (i >= n) break;

        char prop[48];
        int pn = 0;
        while (i < n && s[i] != ':' && pn < 47) {
            char c = lx_lower(s[i]);
            if (!lx_isspace(c)) prop[pn++] = c;
            i++;
        }
        prop[pn] = '\0';
        if (i >= n || s[i] != ':') {
            while (i < n && s[i] != ';') i++;
            continue;
        }
        i++;

        char val[256];
        int vn = 0;
        int depth = 0;
        while (i < n && vn < 255) {
            char c = s[i];
            if (c == '(') depth++;
            if (c == ')') depth--;
            if (c == ';' && depth <= 0) break;
            if (c == '!' ) {
                /* 跳过 !important */
                int j = i;
                while (j < n && s[j] != ';') j++;
                i = j;
                break;
            }
            val[vn++] = c;
            i++;
        }
        val[vn] = '\0';
        while (vn > 0 && lx_isspace(val[vn - 1])) val[--vn] = '\0';

        if (pn > 0 && vn > 0) {
            lx_apply_decl(prop, val, out);
            if (flags) *flags = 1;
        }
        while (i < n && s[i] != ';') i++;
    }
}

static int lx_selector_spec(const char *sel) {
    int spec = 0;
    for (int i = 0; sel[i]; i++) {
        if (sel[i] == '#') spec += 100;
        else if (sel[i] == '.') spec += 10;
        else if (sel[i] >= 'a' && sel[i] <= 'z' && (i == 0 || sel[i - 1] == ' ')) spec += 1;
    }
    return spec;
}

/* 记录一条规则。含伪类/属性选择器/转义冒号的变体不参与静态布局。 */
static void lx_add_rule(const char *sel, int sel_n,
                        const struct LxStyle *decl) {
    if (sel_n <= 0 || sel_n >= 96) return;
    if (!lx_style_has_layout(decl)) return;

    char tmp[96];
    for (int i = 0; i < sel_n; i++) tmp[i] = sel[i];
    tmp[sel_n] = '\0';

    /* 伪类/伪元素/属性选择器：跳过（hover/focus 不影响静态布局） */
    for (int i = 0; tmp[i]; i++) {
        if (tmp[i] == '\\') return;
        if (tmp[i] == ':' || tmp[i] == '[') return;
    }

    if (g_rule_count >= g_rule_cap) {
        g_rule_overflow = 1;
        return;
    }

    /* 只按源码顺序追加：特异性在 match 阶段排序。
     * 这里做插入排序会退化成 O(n^2)（4096 条规则要搬 800 万次），
     * 单次 CSS 解析就会卡住好几秒。 */
    struct LxRule *r = &g_rules[g_rule_count];
    lx_scopy(r->sel, tmp, (int)sizeof(r->sel));
    r->spec = lx_selector_spec(tmp);
    r->d = *decl;
    g_rule_count++;
}

void html_layout_set_viewport(int w, int h) {
    if (w > 0) g_media_w = w;
    if (h > 0) g_media_h = h;
}

static void lx_parse_css_block(const char *s, int n, int apply);

/* CSS 变量的作用域判定。
 *   2 = 根级或主题匹配，允许覆盖同名变量；
 *   1 = 组件级，只在变量缺失时补位；
 *   0 = 主题不匹配，整块忽略。 */
static int lx_var_scope(const char *sel, int n) {
    char tmp[96];
    int t = n < 95 ? n : 95;
    int k = 0;

    for (int i = 0; i < t; i++) {
        char c = lx_lower(sel[i]);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        tmp[k++] = c;
    }
    tmp[k] = '\0';

    if (k == 0) return 2;
    if (lx_seq(tmp, ":root") || lx_seq(tmp, "html") ||
        lx_seq(tmp, "body") || lx_seq(tmp, "*")) return 2;

    if (lx_find_word(tmp, ".dark") >= 0) return g_theme_dark ? 2 : 0;
    if (lx_find_word(tmp, ".light") >= 0) return g_theme_dark ? 0 : 2;

    return 1;
}

static int lx_media_ok(const char *cond, int n) {
    char tmp[160];
    int t = n < 159 ? n : 159;
    for (int i = 0; i < t; i++) tmp[i] = lx_lower(cond[i]);
    tmp[t] = 0;

    int min_ok = 1;
    int max_ok = 1;

    for (int i = 0; i + 8 < t; i++) {
        if (tmp[i] == 'm' && tmp[i + 1] == 'i' && tmp[i + 2] == 'n' &&
            tmp[i + 3] == '-' && tmp[i + 4] == 'w') {
            int p = i + 6;
            while (p < t && tmp[p] != ':') p++;
            if (p < t) {
                p++;
                int px = 0;
                int v = 0;
                int used = lx_int(tmp + p, &v);
                if (used > 0) {
                    px = v;
                    if (g_media_w < px) min_ok = 0;
                }
            }
        }
        if (tmp[i] == 'm' && tmp[i + 1] == 'a' && tmp[i + 2] == 'x' &&
            tmp[i + 3] == '-' && tmp[i + 4] == 'w') {
            int p = i + 6;
            while (p < t && tmp[p] != ':') p++;
            if (p < t) {
                p++;
                int v = 0;
                int used = lx_int(tmp + p, &v);
                if (used > 0 && g_media_w > v) max_ok = 0;
            }
        }
    }

    return min_ok && max_ok;
}

/* 找到与 s[i] 处 '{' 匹配的 '}' 下标；找不到返回 n。 */
static int lx_match_brace(const char *s, int n, int open) {
    int depth = 0;
    for (int i = open; i < n; i++) {
        if (s[i] == '{') depth++;
        else if (s[i] == '}') {
            depth--;
            if (depth == 0) return i;
        }
    }
    return n;
}

/* 解析一段 CSS（可含 @media / @font-face / @keyframes / 普通规则）。 */
static void lx_parse_css_block(const char *s, int n, int apply) {
    int i = 0;

    while (i < n) {
        while (i < n && lx_isspace(s[i])) i++;
        if (i >= n) break;

        /* 注释 */
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i += 2;
            continue;
        }

        if (s[i] == '@') {
            int ns = i + 1;
            int ne = ns;
            while (ne < n && s[ne] != '{' && s[ne] != ';') ne++;
            if (ne >= n) break;

            if (s[ne] == ';') {
                i = ne + 1;
                continue;
            }

            int close = lx_match_brace(s, n, ne);
            if (close <= ne) break;

            int is_media = (ne - ns >= 5 && lx_lower(s[ns]) == 'm' &&
                            lx_lower(s[ns + 1]) == 'e' &&
                            lx_lower(s[ns + 2]) == 'd' &&
                            lx_lower(s[ns + 3]) == 'i' &&
                            lx_lower(s[ns + 4]) == 'a');

            int is_supports = (ne - ns >= 8 && lx_lower(s[ns]) == 's' &&
                               lx_lower(s[ns + 1]) == 'u' &&
                               lx_lower(s[ns + 2]) == 'p' &&
                               lx_lower(s[ns + 3]) == 'p');

            if (is_media) {
                int ok = 1;
                const char *cond = s + ns + 5;
                int cond_n = ne - ns - 5;
                // 只有存在宽度条件时才需要判断；其余媒体类型默认应用
                ok = lx_media_ok(cond, cond_n);
                lx_parse_css_block(s + ne + 1, close - ne - 1, apply && ok);
            } else if (is_supports) {
                lx_parse_css_block(s + ne + 1, close - ne - 1, apply);
            } else {
                /* @font-face / @keyframes / @layer 等：不影响盒模型，跳过 */
            }
            i = close + 1;
            continue;
        }

        /* 普通规则：selector { decls } */
        int sel_start = i;
        while (i < n && s[i] != '{' && s[i] != '}') i++;
        if (i >= n) break;
        if (s[i] == '}') { i++; continue; }

        int sel_end = i;
        int close = lx_match_brace(s, n, i);
        if (close <= i) break;

        if (apply) {
            struct LxStyle decl;
            lx_style_unset(&decl);
            int flags = 0;
            lx_parse_decls(s + i + 1, close - i - 1, &decl, &flags);
            (void)flags;

            /* 变量定义单独收集：--x: value（含在 :root / .dark 里）。
             * 作用域只有根级（:root/html/body/*）与主题类（.dark/.light）
             * 能覆盖同名变量；组件级定义只作为缺失时的兜底。 */
            int var_scope = lx_var_scope(s + sel_start, sel_end - sel_start);
            int p = i + 1;
            while (p < close) {
                while (p < close && (lx_isspace(s[p]) || s[p] == ';')) p++;
                if (p >= close) break;
                if (s[p] == '-' && p + 1 < close && s[p + 1] == '-') {
                    int q = p;
                    char vname[48];
                    int vn = 0;
                    while (q < close && s[q] != ':' && vn < 47) {
                        vname[vn++] = s[q++];
                    }
                    vname[vn] = 0;
                    if (q < close && s[q] == ':') {
                        q++;
                        while (q < close && lx_isspace(s[q])) q++;
                        char vval[64];
                        int vv = 0;
                        int depth = 0;
                        while (q < close && vv < 63) {
                            if (s[q] == '(') depth++;
                            if (s[q] == ')') depth--;
                            if (s[q] == ';' && depth <= 0) break;
                            vval[vv++] = s[q++];
                        }
                        vval[vv] = 0;
                        while (vv > 0 && lx_isspace(vval[vv - 1])) vval[--vv] = 0;
                        if (vn > 2 && var_scope > 0) {
                            int found = -1;
                            for (int k = 0; k < g_var_count; k++) {
                                if (lx_seq(g_vars[k].name, vname)) { found = k; break; }
                            }
                            if (found < 0) {
                                if (g_var_count < LX_MAX_VARS) {
                                    found = g_var_count++;
                                    lx_scopy(g_vars[found].name, vname,
                                             (int)sizeof(g_vars[found].name));
                                    lx_scopy(g_vars[found].value, vval,
                                             (int)sizeof(g_vars[found].value));
                                }
                            } else if (var_scope == 2) {
                                lx_scopy(g_vars[found].value, vval,
                                         (int)sizeof(g_vars[found].value));
                            }
                        }
                    }
                    while (q < close && s[q] != ';') q++;
                    p = q + 1;
                    continue;
                }
                while (p < close && s[p] != ';') p++;
                p++;
            }

            /* 选择器列表：按逗号拆开分别登记 */
            int a = sel_start;
            while (a < sel_end) {
                while (a < sel_end && (lx_isspace(s[a]) || s[a] == ',')) a++;
                if (a >= sel_end) break;
                int b = a;
                while (b < sel_end && s[b] != ',') b++;
                int e0 = b;
                while (e0 > a && lx_isspace(s[e0 - 1])) e0--;
                lx_add_rule(s + a, e0 - a, &decl);
                a = b + 1;
            }
        }

        i = close + 1;
    }
}

static void lx_reparse_css(void) {
    g_rule_count = 0;
    g_rule_overflow = 0;
    g_var_count = 0;
    if (lx_rules_ensure()) lx_parse_css_block(g_css, g_css_len, 1);

    {
        extern void kserial_puts(const char *s);
        extern void kserial_dec32(uint32_t v);
        kserial_puts("[LX] css rules=");
        kserial_dec32((uint32_t)g_rule_count);
        kserial_puts(" vars=");
        kserial_dec32((uint32_t)g_var_count);
        kserial_puts(" overflow=");
        kserial_dec32((uint32_t)g_rule_overflow);
        kserial_puts("\r\n");
    }
}

void html_layout_set_css(const char *css, int len) {
    g_css_len = 0;
    g_css[0] = 0;
    html_layout_add_css(css, len);
}

void html_layout_add_css(const char *css, int len) {
    if (!css || len <= 0) return;
    int room = (int)sizeof(g_css) - 1 - g_css_len;
    if (room <= 0) return;
    if (len > room) len = room;
    for (int i = 0; i < len; i++) g_css[g_css_len + i] = css[i];
    g_css_len += len;
    g_css[g_css_len] = 0;
    lx_reparse_css();
}

void html_layout_set_url(const char *url) {
    lx_scopy(g_base_url, url, (int)sizeof(g_base_url));
}

void html_layout_reset(void) {
    g_css_len = 0;
    g_css[0] = 0;
    g_rule_count = 0;
    g_var_count = 0;
    g_rule_overflow = 0;
    g_base_url[0] = 0;
    html_layout_img_reset();
}

/* ============================================================
 * 选择器匹配
 * ============================================================ */

static const char *lx_attr(JsDomNode *n, const char *name) {
    for (JsDomAttr *a = n->attrs; a; a = a->next) {
        if (lx_strcaseeq(a->name, name)) return a->value;
    }
    return 0;
}

static int lx_class_has(const char *classes, const char *want, int want_n) {
    if (!classes) return 0;
    int i = 0;
    while (classes[i]) {
        while (classes[i] == ' ') i++;
        int s = i;
        while (classes[i] && classes[i] != ' ') i++;
        if (i - s == want_n) {
            int same = 1;
            for (int k = 0; k < want_n; k++) {
                if (classes[s + k] != want[k]) { same = 0; break; }
            }
            if (same) return 1;
        }
    }
    return 0;
}

/* 匹配一个复合选择器（不含空格/'>'）：tag、.class、#id、* 的组合。 */
static int lx_compound_match(const char *sel, int n, JsDomNode *node) {
    if (node->type != JS_NODE_ELEMENT || !node->tag) return 0;

    int i = 0;
    while (i < n) {
        if (sel[i] == '*') { i++; continue; }

        if (sel[i] == '.') {
            i++;
            int s = i;
            while (i < n && sel[i] != '.' && sel[i] != '#' && sel[i] != ':') i++;
            if (!lx_class_has(lx_attr(node, "class"), sel + s, i - s)) return 0;
            continue;
        }
        if (sel[i] == '#') {
            i++;
            int s = i;
            while (i < n && sel[i] != '.' && sel[i] != '#' && sel[i] != ':') i++;
            const char *id = lx_attr(node, "id");
            if (!id) return 0;
            int len = i - s;
            int k = 0;
            while (k < len && id[k]) {
                if (id[k] != sel[s + k]) return 0;
                k++;
            }
            if (k != len || id[k] != 0) return 0;
            continue;
        }
        if (sel[i] == ':') {
            /* 伪类在规则登记阶段已被过滤，这里防御性跳过 */
            return 0;
        }

        /* 标签名 */
        int s = i;
        while (i < n && sel[i] != '.' && sel[i] != '#' && sel[i] != ':') i++;
        int len = i - s;
        if (len > 0) {
            int k = 0;
            while (k < len && node->tag[k]) {
                if (lx_lower(node->tag[k]) != lx_lower(sel[s + k])) return 0;
                k++;
            }
            if (k != len || node->tag[k] != 0) return 0;
        }
    }
    return 1;
}

/* 匹配完整选择器：支持后代与子代（两者按"祖先链存在匹配"处理，
 * 差别只在 Tailwind 的少数写法上，静态布局坐标影响极小）。 */
static int lx_selector_match(const char *sel, JsDomNode *node) {
    /* 从右向左拆段 */
    int ends[8];
    int starts[8];
    int parts = 0;

    int n = lx_slen(sel);
    int i = n - 1;
    while (i >= 0 && parts < 8) {
        while (i >= 0 && (lx_isspace(sel[i]) || sel[i] == '>')) i--;
        if (i < 0) break;
        int e = i;
        while (i >= 0 && !lx_isspace(sel[i]) && sel[i] != '>') i--;
        int s = i + 1;
        ends[parts] = e + 1;
        starts[parts] = s;
        parts++;
    }
    if (parts == 0) return 0;

    if (!lx_compound_match(sel + starts[0], ends[0] - starts[0], node)) return 0;
    if (parts == 1) return 1;

    /* 剩余段在祖先链里按顺序出现即可 */
    JsDomNode *p = node->parent;
    int need = 1;
    while (p && need < parts) {
        if (lx_compound_match(sel + starts[need], ends[need] - starts[need], p)) {
            need++;
        }
        p = p->parent;
    }
    return need == parts;
}

/* ============================================================
 * 样式计算
 * ============================================================ */

static int lx_is_block_tag(const char *tag) {
    static const char *blocks[] = {
        "html", "body", "div", "p", "h1", "h2", "h3", "h4", "h5", "h6",
        "ul", "ol", "li", "section", "header", "footer", "nav", "main",
        "article", "aside", "form", "fieldset", "table", "thead", "tbody",
        "tr", "td", "th", "blockquote", "pre", "figure", "figcaption",
        "hr", "address", "dl", "dt", "dd", "details", "summary", "option",
        "canvas", "video", "textarea", 0
    };
    for (int i = 0; blocks[i]; i++) {
        if (lx_strcaseeq(tag, blocks[i])) return 1;
    }
    return 0;
}

/* 不参与渲染的标签：它们的内容是给浏览器/脚本看的元数据，
 * 一旦被当作文本排进文档流，页面上就会出现整段 JS 源码。 */
static int lx_is_hidden_tag(const char *tag) {
    static const char *hidden[] = {
        "head", "script", "style", "title", "meta", "link", "base",
        "noscript", "template", "param", "source", "track", "datalist", 0
    };
    for (int i = 0; hidden[i]; i++) {
        if (lx_strcaseeq(tag, hidden[i])) return 1;
    }
    return 0;
}

static void lx_tag_defaults(const char *tag, struct LxStyle *s) {
    if (lx_is_hidden_tag(tag)) {
        s->display = LX_NONE;
        return;
    }
    if (lx_strcaseeq(tag, "h1")) {
        s->font_px = 32; s->bold = 1; s->display = LX_BLOCK;
        s->mar[0] = 16; s->mar[2] = 16;
        return;
    }
    if (lx_strcaseeq(tag, "h2")) {
        s->font_px = 24; s->bold = 1; s->display = LX_BLOCK;
        s->mar[0] = 12; s->mar[2] = 12;
        return;
    }
    if (lx_strcaseeq(tag, "h3")) {
        s->font_px = 20; s->bold = 1; s->display = LX_BLOCK;
        s->mar[0] = 8; s->mar[2] = 8;
        return;
    }
    if (lx_strcaseeq(tag, "h4") || lx_strcaseeq(tag, "h5") ||
        lx_strcaseeq(tag, "h6")) {
        s->font_px = 16; s->bold = 1; s->display = LX_BLOCK;
        return;
    }
    if (lx_strcaseeq(tag, "img")) {
        s->display = LX_INLINE_BLOCK;
        return;
    }
    if (lx_strcaseeq(tag, "button")) {
        s->display = LX_INLINE_BLOCK;
        return;
    }
    if (lx_is_block_tag(tag)) {
        s->display = LX_BLOCK;
        return;
    }
    s->display = LX_INLINE;
}

/* 合并父样式（继承字段）与默认值、规则、内联 style，得到最终样式。 */
static void lx_compute_style(JsDomNode *n, const struct LxStyle *parent,
                             struct LxStyle *out) {
    lx_style_unset(out);

    /* 1) 继承 */
    out->font_px = parent->font_px;
    out->line_px = parent->line_px;
    out->color = parent->color;
    out->bold = parent->bold;
    out->text_align = parent->text_align;

    /* 2) 标签默认 */
    struct LxStyle tagd;
    lx_style_unset(&tagd);
    if (n->tag) lx_tag_defaults(n->tag, &tagd);

    /* 3) 规则覆盖：先收集匹配项，再按特异性升序应用（同特异性保持
     * 源码顺序）。匹配到的规则通常只有几十条，排序成本可以忽略。 */
    {
    int rule_idx[64];
    int rule_n = 0;
    for (int i = 0; i < g_rule_count; i++) {
        if (!lx_selector_match(g_rules[i].sel, n)) continue;
        if (rule_n < 64) rule_idx[rule_n++] = i;
    }
    for (int a = 1; a < rule_n; a++) {
        int key = rule_idx[a];
        int b = a - 1;
        while (b >= 0 && g_rules[rule_idx[b]].spec > g_rules[key].spec) {
            rule_idx[b + 1] = rule_idx[b];
            b--;
        }
        rule_idx[b + 1] = key;
    }
    for (int k = 0; k < rule_n; k++) {
        const struct LxStyle *d = &g_rules[rule_idx[k]].d;

        if (d->display != LX_UNSET) out->display = d->display;
        if (d->pos != LX_UNSET) out->pos = d->pos;
        if (d->flex_dir != LX_UNSET) out->flex_dir = d->flex_dir;
        if (d->justify != LX_UNSET) out->justify = d->justify;
        if (d->align != LX_UNSET) out->align = d->align;
        if (d->wrap != LX_UNSET) out->wrap = d->wrap;
        if (d->grow != LX_UNSET) out->grow = d->grow;
        if (d->shrink != LX_UNSET) out->shrink = d->shrink;
        if (d->font_px != LX_UNSET) out->font_px = d->font_px;
        if (d->line_px != LX_UNSET) out->line_px = d->line_px;
        if (d->bold != LX_UNSET) out->bold = d->bold;
        if (d->color != LX_UNSET) out->color = d->color;
        if (d->bg != LX_UNSET) out->bg = d->bg;
        if (d->radius != LX_UNSET) out->radius = d->radius;
        if (d->border_w != LX_UNSET) out->border_w = d->border_w;
        if (d->border_c != LX_UNSET) out->border_c = d->border_c;
        for (int k = 0; k < 4; k++) {
            if (d->pad[k] != LX_UNSET) out->pad[k] = d->pad[k];
            if (d->mar[k] != LX_UNSET) out->mar[k] = d->mar[k];
        }
        if (d->w != LX_UNSET) { out->w = d->w; out->w_pct = LX_UNSET; }
        if (d->w_pct != LX_UNSET) out->w_pct = d->w_pct;
        if (d->h != LX_UNSET) { out->h = d->h; out->h_pct = LX_UNSET; }
        if (d->h_pct != LX_UNSET) out->h_pct = d->h_pct;
        if (d->min_w != LX_UNSET) out->min_w = d->min_w;
        if (d->max_w != LX_UNSET) out->max_w = d->max_w;
        if (d->gap != LX_UNSET) out->gap = d->gap;
        if (d->grid_cols != LX_UNSET) out->grid_cols = d->grid_cols;
        if (d->text_align != LX_UNSET) out->text_align = d->text_align;
        if (d->left != LX_UNSET) out->left = d->left;
        if (d->right != LX_UNSET) out->right = d->right;
        if (d->top != LX_UNSET) out->top = d->top;
        if (d->bottom != LX_UNSET) out->bottom = d->bottom;
        out->pos_flags |= d->pos_flags;
        if (d->box_sizing != LX_UNSET) out->box_sizing = d->box_sizing;
        if (d->line_mul != LX_UNSET) {
            out->line_mul = d->line_mul;
            out->line_px = LX_UNSET;
        }
        if (d->basis != 0) out->basis = d->basis;
        if (d->shadow != LX_UNSET) out->shadow = d->shadow;
        if (d->shadow_c != LX_UNSET) out->shadow_c = d->shadow_c;
        if (d->grad_top != LX_UNSET) {
            out->grad_top = d->grad_top;
            out->grad_bot = d->grad_bot;
        }
        if (d->grid_min != LX_UNSET) out->grid_min = d->grid_min;
        if (d->grid_auto != LX_UNSET) out->grid_auto = d->grid_auto;
    }
    }

    /* 4) 内联 style 属性优先于样式表 */
    const char *inline_style = lx_attr(n, "style");
    if (inline_style && inline_style[0]) {
        struct LxStyle is;
        lx_style_unset(&is);
        int flags = 0;
        lx_parse_decls(inline_style, lx_slen(inline_style), &is, &flags);
        (void)flags;

        if (is.display != LX_UNSET) out->display = is.display;
        if (is.pos != LX_UNSET) out->pos = is.pos;
        if (is.flex_dir != LX_UNSET) out->flex_dir = is.flex_dir;
        if (is.justify != LX_UNSET) out->justify = is.justify;
        if (is.align != LX_UNSET) out->align = is.align;
        if (is.grow != LX_UNSET) out->grow = is.grow;
        if (is.font_px != LX_UNSET) out->font_px = is.font_px;
        if (is.line_px != LX_UNSET) out->line_px = is.line_px;
        if (is.bold != LX_UNSET) out->bold = is.bold;
        if (is.color != LX_UNSET) out->color = is.color;
        if (is.bg != LX_UNSET) out->bg = is.bg;
        if (is.radius != LX_UNSET) out->radius = is.radius;
        if (is.border_w != LX_UNSET) out->border_w = is.border_w;
        if (is.border_c != LX_UNSET) out->border_c = is.border_c;
        for (int k = 0; k < 4; k++) {
            if (is.pad[k] != LX_UNSET) out->pad[k] = is.pad[k];
            if (is.mar[k] != LX_UNSET) out->mar[k] = is.mar[k];
        }
        if (is.w != LX_UNSET) { out->w = is.w; out->w_pct = LX_UNSET; }
        if (is.w_pct != LX_UNSET) out->w_pct = is.w_pct;
        if (is.h != LX_UNSET) { out->h = is.h; out->h_pct = LX_UNSET; }
        if (is.h_pct != LX_UNSET) out->h_pct = is.h_pct;
        if (is.min_w != LX_UNSET) out->min_w = is.min_w;
        if (is.max_w != LX_UNSET) out->max_w = is.max_w;
        if (is.gap != LX_UNSET) out->gap = is.gap;
        if (is.grid_cols != LX_UNSET) out->grid_cols = is.grid_cols;
        if (is.text_align != LX_UNSET) out->text_align = is.text_align;
        if (is.left != LX_UNSET) out->left = is.left;
        if (is.right != LX_UNSET) out->right = is.right;
        if (is.top != LX_UNSET) out->top = is.top;
        if (is.bottom != LX_UNSET) out->bottom = is.bottom;
        out->pos_flags |= is.pos_flags;
        if (is.box_sizing != LX_UNSET) out->box_sizing = is.box_sizing;
        if (is.line_mul != LX_UNSET) {
            out->line_mul = is.line_mul;
            out->line_px = LX_UNSET;
        }
        if (is.basis != 0) out->basis = is.basis;
        if (is.shadow != LX_UNSET) out->shadow = is.shadow;
        if (is.shadow_c != LX_UNSET) out->shadow_c = is.shadow_c;
        if (is.grad_top != LX_UNSET) {
            out->grad_top = is.grad_top;
            out->grad_bot = is.grad_bot;
        }
        if (is.grid_min != LX_UNSET) out->grid_min = is.grid_min;
        if (is.grid_auto != LX_UNSET) out->grid_auto = is.grid_auto;
    }

    /* 5) 标签默认只填"仍然未设置"的字段 */
    if (out->display == LX_UNSET) out->display = (tagd.display != LX_UNSET) ? tagd.display : LX_INLINE;
    if (out->font_px == LX_UNSET) out->font_px = (tagd.font_px != LX_UNSET) ? tagd.font_px : 16;
    if (out->bold == LX_UNSET) out->bold = (tagd.bold != LX_UNSET) ? tagd.bold : 0;
    if (out->color == LX_UNSET) out->color = 0x1A1A1A;
    if (out->text_align == LX_UNSET) out->text_align = 0;
    if (out->pos == LX_UNSET) out->pos = 0;
    if (out->flex_dir == LX_UNSET) out->flex_dir = 0;
    if (out->justify == LX_UNSET) out->justify = LX_JUSTIFY_START;
    if (out->align == LX_UNSET) out->align = LX_ALIGN_STRETCH;
    if (out->grow == LX_UNSET) out->grow = 0;
    if (out->gap == LX_UNSET) out->gap = 0;
    if (out->radius == LX_UNSET) out->radius = 0;
    if (out->border_w == LX_UNSET) out->border_w = 0;
    if (out->border_c == LX_UNSET) out->border_c = 0x888888;
    if (out->min_w == LX_UNSET) out->min_w = 0;
    if (out->max_w == LX_UNSET) out->max_w = 0;
    if (out->w == LX_UNSET) out->w = 0;
    if (out->w_pct == LX_UNSET) out->w_pct = 0;
    if (out->h == LX_UNSET) out->h = 0;
    if (out->h_pct == LX_UNSET) out->h_pct = 0;
    for (int k = 0; k < 4; k++) {
        if (out->pad[k] == LX_UNSET) out->pad[k] = 0;
        if (out->mar[k] == LX_UNSET) out->mar[k] = 0;
    }
    if (out->left == LX_UNSET) out->left = 0;
    if (out->right == LX_UNSET) out->right = 0;
    if (out->top == LX_UNSET) out->top = 0;
    if (out->bottom == LX_UNSET) out->bottom = 0;
    if (out->box_sizing == LX_UNSET) out->box_sizing = 0;
    if (out->shadow == LX_UNSET) out->shadow = 0;
    if (out->shadow_c == LX_UNSET) out->shadow_c = 0x000000;
    if (out->grid_min == LX_UNSET) out->grid_min = 0;
    if (out->grid_auto == LX_UNSET) out->grid_auto = 0;

    /* 行高：line-height 的倍数（×100）优先，其次继承到的像素值，
     * 都没有时按 1.2 倍字号。倍数保留小数，1.5 不会被截成 1。 */
    if (out->line_mul != LX_UNSET && out->line_mul > 0) {
        out->line_px = (out->font_px * out->line_mul) / 100;
    } else if (out->line_px == LX_UNSET) {
        out->line_px = (out->font_px * 12) / 10;
    }
    if (out->line_px < out->font_px) out->line_px = out->font_px;
}

/* ============================================================
 * 远程图片（与 html.c 的槽位独立：布局引擎有自己的 base URL 与尺寸规则）
 * ============================================================ */

struct LxImg {
    int used;
    char url[512];
    int ticket;
    int handle;
    int failed;
};

static struct LxImg g_limg[LX_MAX_IMG];
static uint8_t g_limg_buf[LX_IMG_BYTES];

static void lx_img_resolve(const char *src, char *out, int cap) {
    int pos = 0;
    out[0] = 0;
    if (!src || !src[0] || cap < 16) return;

    int has_scheme = 0;
    for (int i = 0; src[i] && src[i] != '/' && src[i] != ':'; i++) {
        if (src[i] == ':') has_scheme = 1;
    }
    if (has_scheme) {
        while (src[pos] && pos < cap - 1) { out[pos] = src[pos]; pos++; }
        out[pos] = 0;
        return;
    }

    if (src[0] == '/' && src[1] == '/') {
        const char *scheme = "https:";
        if (g_base_url[0] == 'h' && g_base_url[1] == 't' && g_base_url[2] == 't' &&
            g_base_url[3] == 'p' && g_base_url[4] == ':' && g_base_url[5] == '/' &&
            g_base_url[6] == '/') {
            scheme = "http:";
        }
        for (int i = 0; scheme[i] && pos < cap - 1; i++) out[pos++] = scheme[i];
        for (int i = 0; src[i] && pos < cap - 1; i++) out[pos++] = src[i];
        out[pos] = 0;
        return;
    }

    int base_end = 0;
    for (int i = 0; g_base_url[i]; i++) {
        if (g_base_url[i] == ':' && g_base_url[i + 1] == '/' &&
            g_base_url[i + 2] == '/') {
            base_end = i + 3;
            while (g_base_url[base_end] && g_base_url[base_end] != '/') base_end++;
            break;
        }
    }

    if (src[0] == '/') {
        for (int i = 0; i < base_end && pos < cap - 1; i++) out[pos++] = g_base_url[i];
        for (int i = 0; src[i] && pos < cap - 1; i++) out[pos++] = src[i];
        out[pos] = 0;
        return;
    }

    int cut = 0;
    for (int i = 0; g_base_url[i]; i++) {
        if (g_base_url[i] == '/') cut = i + 1;
    }
    if (cut == 0) cut = base_end;
    for (int i = 0; i < cut && pos < cap - 1; i++) out[pos++] = g_base_url[i];
    for (int i = 0; src[i] && pos < cap - 1; i++) out[pos++] = src[i];
    out[pos] = 0;
}

static int lx_img_slot(const char *src) {
    char url[512];
    lx_img_resolve(src, url, (int)sizeof(url));
    if (!url[0]) return -1;

    for (int i = 0; i < LX_MAX_IMG; i++) {
        if (!g_limg[i].used) continue;
        if (lx_seq(g_limg[i].url, url)) return i;
    }
    for (int i = 0; i < LX_MAX_IMG; i++) {
        if (g_limg[i].used) continue;
        g_limg[i].used = 1;
        g_limg[i].ticket = -1;
        g_limg[i].handle = IMAGE_NONE;
        g_limg[i].failed = 0;
        lx_scopy(g_limg[i].url, url, (int)sizeof(g_limg[i].url));
        return i;
    }
    return -1;
}

void html_layout_img_reset(void) {
    for (int i = 0; i < LX_MAX_IMG; i++) {
        if (g_limg[i].used && g_limg[i].ticket >= 0) {
            net_async_release(g_limg[i].ticket);
        }
        g_limg[i].used = 0;
        g_limg[i].ticket = -1;
        g_limg[i].handle = IMAGE_NONE;
        g_limg[i].failed = 0;
        g_limg[i].url[0] = 0;
    }
}

int html_layout_img_tick(void) {
    for (int i = 0; i < LX_MAX_IMG; i++) {
        struct LxImg *im = &g_limg[i];
        if (!im->used || im->ticket < 0) continue;

        int st = net_async_state(im->ticket);
        if (st == NET_ASYNC_PENDING || st == NET_ASYNC_RUNNING) return 0;
        if (st == NET_ASYNC_FREE) {
            im->ticket = -1;
            im->failed = 1;
            return 1;
        }

        int code = 0;
        int len = 0;
        uint32_t total = 0;
        net_async_take(im->ticket, &code, &len, &total);
        im->ticket = -1;

        if (len <= 0) {
            im->failed = 1;
            return 1;
        }
        int h = image_load_memory(im->url, g_limg_buf, len);
        if (h == IMAGE_NONE) im->failed = 1;
        else im->handle = h;
        return 1;
    }
    return 0;
}

/* 图片开始下载（布局阶段调用）。返回槽位。 */
static int lx_img_start(const char *src) {
    int slot = lx_img_slot(src);
    if (slot < 0) return -1;
    struct LxImg *im = &g_limg[slot];
    if (im->handle == IMAGE_NONE && im->ticket < 0 && !im->failed) {
        im->ticket = net_async_submit(NET_ASYNC_GET, im->url, 0, 0,
                                      (char *)g_limg_buf,
                                      (int)sizeof(g_limg_buf) - 1, 0);
        if (im->ticket < 0) im->failed = 1;
    }
    return slot;
}

/* ============================================================
 * 行内文字流
 * ============================================================ */

struct LxFlow {
    int active;
    int x0;
    int right;
    int line_top;
    int line_h;
    int pen_x;
    int bottom;
    int align;
    int max_pen;
    int gn;                 /* 当前行已缓冲的字形数 */
};

/* 行内字形缓冲：text-align 必须等整行宽度确定后才能决定起点，
 * 所以绘制推迟到行末（换行/结束）统一 flush。 */
struct LxGlyph {
    int      x;
    int      base_off;
    int      em;
    int      bold;
    uint32_t cp;
    uint32_t color;
};

#define LX_GLYPH_MAX 1024
static struct LxGlyph g_glyphs[LX_GLYPH_MAX];

static int lx_em_h(const struct LxStyle *st) {
    int em = (st->font_px * 12) / 10;
    if (em < 8) em = 8;
    return em;
}

static int lx_char_adv(uint32_t cp, const struct LxStyle *st) {
    int em = lx_em_h(st);
    int adv = 0;
    /* 只读 hmtx，不栅格化字形：布局每帧要量几千个字符 */
    if (slyertype_advance_cp(cp, em, &adv) && adv > 0) return adv;
    if (utf32_width(cp) == 2) return st->font_px;
    return (st->font_px / 2) > 0 ? (st->font_px / 2) : 6;
}

/* 把当前行缓冲的字形按 text-align 平移后真正画出来。 */
static void lx_flow_flush(struct LxFlow *f) {
    int n = f->gn;
    f->gn = 0;
    if (n <= 0) return;
    if (!g_draw) return;

    int line_w = f->max_pen - f->x0;
    if (line_w < 0) line_w = 0;
    int avail = f->right - f->x0;
    int off = 0;
    if (f->align == 1) off = (avail - line_w) / 2;
    else if (f->align == 2) off = avail - line_w;
    if (off < 0) off = 0;

    int sy = f->line_top - g_scroll;
    for (int i = 0; i < n; i++) {
        struct LxGlyph *g = &g_glyphs[i];
        int gx = g->x + off;
        int gy = sy + g->base_off;
        if (g->bold) {
            (void)slyertype_draw_at_buf(gx + 1, gy, g->em, g->cp, g->color);
        }
        (void)slyertype_draw_at_buf(gx, gy, g->em, g->cp, g->color);
    }
}

static void lx_flow_begin(struct LxFlow *f, int x, int y, int w, int line_h, int align) {
    f->active = 1;
    f->x0 = x;
    f->right = x + w;
    f->line_top = y;
    f->line_h = line_h > 0 ? line_h : 16;
    f->pen_x = x;
    f->bottom = y + f->line_h;
    f->align = align;
    f->max_pen = x;
    f->gn = 0;
}

static void lx_flow_newline(struct LxFlow *f) {
    if (!f->active) return;
    lx_flow_flush(f);
    f->line_top += f->line_h;
    f->pen_x = f->x0;
    f->max_pen = f->x0;
    if (f->line_top + f->line_h > f->bottom) f->bottom = f->line_top + f->line_h;
}

static void lx_flow_end(struct LxFlow *f) {
    if (!f->active) return;
    lx_flow_flush(f);
    f->active = 0;
}

/* 排一段文字：测量始终进行，绘制进缓冲，行末 flush。 */
static void lx_flow_text(struct LxFlow *f, const char *txt,
                         const struct LxStyle *st, int draw) {
    if (!f->active || !txt) return;

    int em = lx_em_h(st);
    int asc = 0;
    int desc = 0;
    slyertype_metrics(em, &asc, &desc);
    if (asc <= 0) {
        asc = (st->font_px * 4) / 5;
        desc = st->font_px - asc;
    }
    int baseline_off = (f->line_h - (asc + desc)) / 2 + asc;
    if (baseline_off < asc) baseline_off = asc;

    const uint8_t *p = (const uint8_t *)txt;
    int i = 0;

    while (txt[i]) {
        uint32_t cp = 0;
        int used = utf8_decode(p + i, 4, &cp);
        if (used <= 0) { i++; continue; }

        if (cp == '\n') {
            lx_flow_newline(f);
            i += used;
            continue;
        }
        if (cp == '\r' || cp == '\t') { i += used; continue; }

        int adv = lx_char_adv(cp, st);

        /* 行首空格不占位（HTML 折叠空白） */
        if (cp == ' ' && f->pen_x == f->x0) { i += used; continue; }

        if (f->pen_x + adv > f->right && f->pen_x > f->x0) {
            lx_flow_newline(f);
            if (cp == ' ') { i += used; continue; }
        }

        if (draw && f->gn < LX_GLYPH_MAX) {
            struct LxGlyph *g = &g_glyphs[f->gn++];
            g->x = f->pen_x;
            g->base_off = baseline_off;
            g->em = em;
            g->bold = st->bold;
            g->cp = cp;
            g->color = (uint32_t)st->color;
        }

        f->pen_x += adv;
        if (f->pen_x > f->max_pen) f->max_pen = f->pen_x;
        i += used;
    }
}

/* ============================================================
 * 链接热区
 * ============================================================ */

struct LxLink {
    int x, y, w, h;
    char href[192];
};

static struct LxLink g_links[96];
static int g_link_count;

static void lx_link_add(int x, int y, int w, int h, const char *href) {
    if (!href || !href[0] || g_link_count >= 96) return;
    struct LxLink *l = &g_links[g_link_count++];
    l->x = x;
    l->y = y;
    l->w = w;
    l->h = h;
    lx_scopy(l->href, href, (int)sizeof(l->href));
}

int html_layout_link_at(int px, int py, char *out, int cap) {
    for (int i = 0; i < g_link_count; i++) {
        struct LxLink *l = &g_links[i];
        if (px >= l->x && px < l->x + l->w && py >= l->y && py < l->y + l->h) {
            lx_scopy(out, l->href, cap);
            return 1;
        }
    }
    return 0;
}

/* ============================================================
 * 布局核心
 * ============================================================ */

/* margin 可能被标记成 auto：参与几何计算时按 0 处理，
 * 真正的分配在盒宽确定之后按剩余空间处理。 */
static int lx_mar_px(int v) {
    if (v == LX_AUTO || v == LX_UNSET) return 0;
    return v;
}

/* ============================================================
 * position:fixed 元素
 * ------------------------------------------------------------
 * fixed 相对视口定位，不随页面滚动。布局阶段由文档流遇到时登记，
 * 等主体内容排完再统一排版并画在最上层（导航栏压在内容之上）。
 * 绘制路径统一做 "y - g_scroll"，所以这里给 fixed 的 y 预加滚动量，
 * 抵消绘制偏移后正好停在视口内的固定位置。
 * ============================================================ */

struct LxFixedNode {
    JsDomNode *node;
    struct LxStyle st;
};

#define LX_FIXED_MAX 16
static struct LxFixedNode g_fixed[LX_FIXED_MAX];
static int g_fixed_count;

static int lx_layout_element(JsDomNode *n, const struct LxStyle *st,
                             int x, int y, int avail_w, int draw);

static void lx_fixed_add(JsDomNode *n, const struct LxStyle *st) {
    if (g_fixed_count >= LX_FIXED_MAX) return;
    g_fixed[g_fixed_count].node = n;
    g_fixed[g_fixed_count].st = *st;
    g_fixed_count++;
}

static void lx_fixed_layout(void) {
    for (int i = 0; i < g_fixed_count; i++) {
        struct LxFixedNode *f = &g_fixed[i];
        struct LxStyle *s = &f->st;

        int fw;
        if (s->w > 0) {
            fw = s->w;
        } else if (s->w_pct > 0) {
            fw = g_vw * s->w_pct / 100;
        } else if ((s->pos_flags & 1) && (s->pos_flags & 2)) {
            fw = g_vw - s->left - s->right;
        } else if (s->pos_flags & 1) {
            fw = g_vw - s->left;
        } else if (s->pos_flags & 2) {
            fw = g_vw - s->right;
        } else {
            fw = g_vw;
        }
        if (fw < 0) fw = 0;

        int fh;
        if (s->h > 0) {
            fh = s->h;
        } else if ((s->pos_flags & 4) && (s->pos_flags & 8)) {
            fh = g_vh - s->top - s->bottom;
        } else {
            fh = 0;
        }
        if (fh < 0) fh = 0;

        int fx = g_vx + ((s->pos_flags & 1) ? s->left : 0);
        if ((s->pos_flags & 2) && !(s->pos_flags & 1)) {
            fx = g_vx + g_vw - s->right - fw;
        }

        /* 预加滚动量：绘制时统一减 g_scroll，结果等于贴在视口上 */
        int fy = g_vy + g_scroll + ((s->pos_flags & 4) ? s->top : 0);
        if ((s->pos_flags & 8) && !(s->pos_flags & 4)) {
            fy = g_vy + g_scroll + g_vh - s->bottom - fh;
        }

        lx_layout_element(f->node, s, fx, fy, fw, 1);
    }
}

/* 圆角矩形在给定行上的水平内缩量：圆心在 (radius, radius)，
 * 与 ui.c 的圆角填充保持同一几何，边框环才能贴合背景。 */
static int lx_round_inset(int radius, int dy) {
    int d = radius - dy - 1;
    if (d < 0) d = 0;
    int sq = radius * radius - d * d;
    if (sq < 0) sq = 0;
    return radius - lx_isqrt(sq);
}

/* 逐行画圆角边框环（只画边框像素，不覆盖背景）。 */
static void lx_paint_border_round(int x, int sy, int w, int h,
                                  int radius, int bw, uint32_t bc) {
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;

    for (int dy = 0; dy < h; dy++) {
        int inset = 0;
        if (radius > 0 && dy < radius) {
            inset = lx_round_inset(radius, dy);
        } else if (radius > 0 && dy >= h - radius) {
            inset = lx_round_inset(radius, h - 1 - dy);
        }

        int left = x + inset;
        int right = x + w - inset;
        int span = right - left;
        if (span <= 0) continue;

        if (dy < bw || dy >= h - bw) {
            vbe_fill_rect((uint16_t)left, (uint16_t)(sy + dy),
                          (uint16_t)span, 1, bc);
        } else if (span > 2 * bw) {
            vbe_fill_rect((uint16_t)left, (uint16_t)(sy + dy),
                          (uint16_t)bw, 1, bc);
            vbe_fill_rect((uint16_t)(right - bw), (uint16_t)(sy + dy),
                          (uint16_t)bw, 1, bc);
        } else {
            vbe_fill_rect((uint16_t)left, (uint16_t)(sy + dy),
                          (uint16_t)span, 1, bc);
        }
    }
}

static void lx_paint_box(int x, int y, int w, int h, const struct LxStyle *st) {
    if (!g_draw || w <= 0 || h <= 0) return;

    int sy = y - g_scroll;
    ui_rect r;
    r.x = x; r.y = sy; r.w = w; r.h = h;

    /* 阴影先画，随后被盒子本体覆盖，只留外圈柔和过渡 */
    if (st->shadow > 0) {
        ui_shadow(r, st->radius, st->shadow);
    }

    if (st->grad_top != LX_UNSET) {
        uint32_t top = (uint32_t)st->grad_top;
        uint32_t bot = (st->grad_bot != LX_UNSET) ? (uint32_t)st->grad_bot : top;
        if (st->radius > 0) {
            ui_round_gradient(r, st->radius, top, bot);
        } else {
            ui_gradient_v(r, top, bot);
        }
    } else if (st->bg >= 0) {
        if (st->radius > 0) {
            ui_round_fill(r, st->radius, (uint32_t)st->bg);
        } else {
            vbe_fill_rect((uint16_t)x, (uint16_t)sy, (uint16_t)w, (uint16_t)h,
                          (uint32_t)st->bg);
        }
    }

    if (st->border_w > 0) {
        int bw = st->border_w;
        uint32_t bc = (uint32_t)st->border_c;
        if (st->radius > 0) {
            lx_paint_border_round(x, sy, w, h, st->radius, bw, bc);
        } else {
            vbe_fill_rect((uint16_t)x, (uint16_t)sy, (uint16_t)w, (uint16_t)bw, bc);
            vbe_fill_rect((uint16_t)x, (uint16_t)(sy + h - bw), (uint16_t)w, (uint16_t)bw, bc);
            vbe_fill_rect((uint16_t)x, (uint16_t)sy, (uint16_t)bw, (uint16_t)h, bc);
            vbe_fill_rect((uint16_t)(x + w - bw), (uint16_t)sy, (uint16_t)bw, (uint16_t)h, bc);
        }
    }
}

static int lx_text_width(const char *txt, const struct LxStyle *st) {
    int w = 0;
    int i = 0;
    int line = 0;
    const uint8_t *p = (const uint8_t *)txt;

    while (txt[i]) {
        uint32_t cp = 0;
        int used = utf8_decode(p + i, 4, &cp);
        if (used <= 0) { i++; continue; }
        if (cp == '\n') {
            if (line > w) w = line;
            line = 0;
            i += used;
            continue;
        }
        if (cp == '\r' || cp == '\t') { i += used; continue; }
        line += lx_char_adv(cp, st);
        i += used;
    }
    if (line > w) w = line;
    return w;
}

static int lx_intrinsic_width(JsDomNode *n, const struct LxStyle *st, int depth);

static int lx_intrinsic_children(JsDomNode *n, const struct LxStyle *st, int depth) {
    int best = 0;
    int run = 0;
    int has_inline = 0;

    for (JsDomNode *c = n->first; c; c = c->next) {
        if (c->type == JS_NODE_TEXT && c->text) {
            int w = lx_text_width(c->text, st);
            if (w > best) best = w;
            run += w;
            if (run > best) best = run;
            has_inline = 1;
            continue;
        }
        if (c->type != JS_NODE_ELEMENT || !c->tag) continue;

        struct LxStyle cs;
        lx_compute_style(c, st, &cs);
        if (cs.display == LX_NONE) continue;

        int w = lx_intrinsic_width(c, &cs, depth + 1);
        w += lx_mar_px(cs.mar[1]) + lx_mar_px(cs.mar[3]);

        if (cs.display == LX_INLINE || cs.display == LX_INLINE_BLOCK) {
            run += w;
            if (run > best) best = run;
            has_inline = 1;
        } else {
            if (run > best) best = run;
            run = 0;
            if (w > best) best = w;
        }
    }
    if (run > best) best = run;
    (void)has_inline;
    return best;
}

static int lx_intrinsic_width(JsDomNode *n, const struct LxStyle *st, int depth) {
    if (depth > 40) return 0;

    if (st->w > 0) return st->w;

    int inner = lx_intrinsic_children(n, st, depth);
    inner += st->pad[1] + st->pad[3] + 2 * st->border_w;
    return inner;
}

static int lx_layout_element_ex(JsDomNode *n, const struct LxStyle *st,
                                int x, int y, int avail_w, int draw, int min_h);
static int lx_layout_children(JsDomNode *n, const struct LxStyle *st,
                              int cx, int cy, int cw, int draw);
static int lx_flex_grid_layout(JsDomNode *n, const struct LxStyle *st,
                               int cx, int cy, int cw, int draw);

static void lx_flow_inline_node(struct LxFlow *f, JsDomNode *n,
                                const struct LxStyle *st, int draw) {
    for (JsDomNode *c = n->first; c; c = c->next) {
        if (c->type == JS_NODE_TEXT && c->text) {
            lx_flow_text(f, c->text, st, draw);
            continue;
        }
        if (c->type != JS_NODE_ELEMENT || !c->tag) continue;

        struct LxStyle cs;
        lx_compute_style(c, st, &cs);
        if (cs.display == LX_NONE) continue;
        if (cs.display == LX_INLINE) {
            lx_flow_inline_node(f, c, &cs, draw);
            continue;
        }
        /* inline 元素里出现块级子节点：按行内文字处理，保持简单 */
        lx_flow_inline_node(f, c, &cs, draw);
    }
}

static int lx_layout_image(JsDomNode *n, const struct LxStyle *st,
                           int x, int y, int avail_w, int draw, int *out_w) {
    const char *src = lx_attr(n, "src");
    int iw = 0;
    int ih = 0;

    if (src && src[0]) {
        int slot = lx_img_start(src);
        if (slot >= 0 && g_limg[slot].handle != IMAGE_NONE) {
            iw = image_width(g_limg[slot].handle);
            ih = image_height(g_limg[slot].handle);
        }
    }

    /* HTML 的 width/height 属性等价于 CSS 宽高，但优先级更低：
     * 站点上的 logo/图标大量用属性写成固定尺寸，不读会全部失真。 */
    int attr_w = 0;
    int attr_h = 0;
    {
        const char *wa = lx_attr(n, "width");
        if (wa && wa[0]) {
            int v = 0;
            if (lx_int(wa, &v) > 0 && v > 0) attr_w = v;
        }
        const char *ha = lx_attr(n, "height");
        if (ha && ha[0]) {
            int v = 0;
            if (lx_int(ha, &v) > 0 && v > 0) attr_h = v;
        }
    }

    int want_w = 0;
    if (st->w > 0) want_w = st->w;
    else if (st->w_pct > 0) want_w = avail_w * st->w_pct / 100;
    else if (attr_w > 0) want_w = attr_w;

    if (want_w > 0) {
        if (iw > 0 && ih > 0) ih = ih * want_w / iw;
        iw = want_w;
    }
    if (st->h > 0) ih = st->h;
    else if (attr_h > 0) ih = attr_h;

    if (iw <= 0) iw = 24;
    if (ih <= 0) ih = 24;

    if (draw) {
        int sy = y - g_scroll;
        if (src && src[0]) {
            int slot = lx_img_slot(src);
            if (slot >= 0 && g_limg[slot].handle != IMAGE_NONE) {
                image_draw_scaled(g_limg[slot].handle, x, sy, iw, ih);
            } else {
                /* 未就绪：画一个淡框占位，尺寸与最终一致，版面不跳动 */
                vbe_fill_rect((uint16_t)x, (uint16_t)sy, (uint16_t)iw, (uint16_t)ih,
                              0x2A2A2A);
            }
        }
    }

    if (out_w) *out_w = iw;
    return ih;
}

/* margin 可能被标记成 auto：参与几何计算时按 0 处理，
 * 真正的分配在盒宽确定之后按剩余空间处理。 */
/* 块级元素布局：返回"含 margin 的总高度"。
 * min_h 用于 flex 的 align-items:stretch —— 子项没有显式高度时
 * 盒子高度被拉伸到行高，与 Chrome 的 cross-size 计算一致。 */
static int lx_layout_element_ex(JsDomNode *n, const struct LxStyle *st,
                                int x, int y, int avail_w, int draw, int min_h) {
    int ml = lx_mar_px(st->mar[3]);
    int mr = lx_mar_px(st->mar[1]);
    int mt = lx_mar_px(st->mar[0]);
    int mb = lx_mar_px(st->mar[2]);
    int auto_l = (st->mar[3] == LX_AUTO);
    int auto_r = (st->mar[1] == LX_AUTO);

    int my = y + mt;
    int aw = avail_w - ml - mr;
    if (aw < 0) aw = 0;

    if (n->type == JS_NODE_ELEMENT && n->tag && lx_strcaseeq(n->tag, "img")) {
        int iw = 0;
        int ih = lx_layout_image(n, st, x + ml, my, aw, draw, &iw);
        return ih + mt + mb;
    }

    int pad_l = st->pad[3];
    int pad_t = st->pad[0];
    int pad_r = st->pad[1];
    int pad_b = st->pad[2];
    int bw = st->border_w;
    int outer_x = pad_l + pad_r + 2 * bw;
    int outer_y = pad_t + pad_b + 2 * bw;

    /* 盒子宽度（box_w 始终是"外框宽"，即 border-box 语义） */
    int box_w;
    if (st->w_pct > 0) {
        box_w = aw * st->w_pct / 100;
        if (!st->box_sizing) box_w += outer_x;
    } else if (st->w > 0) {
        box_w = st->w;
        if (!st->box_sizing) box_w += outer_x;
    } else if (st->display == LX_BLOCK || st->display == LX_FLEX ||
               st->display == LX_GRID) {
        box_w = aw;
    } else {
        int intr = lx_intrinsic_width(n, st, 0);
        if (intr > aw) intr = aw;
        if (intr < 0) intr = 0;
        box_w = intr;
    }

    if (st->max_w > 0 && box_w > st->max_w) box_w = st->max_w;
    if (st->min_w > 0 && box_w < st->min_w) box_w = st->min_w;
    if (box_w < 0) box_w = 0;
    if (box_w > aw) box_w = aw;

    /* margin:auto 吸收剩余宽度（mx-auto 容器居中靠这一条） */
    int spare = aw - box_w;
    if (spare < 0) spare = 0;
    if (auto_l && auto_r) {
        ml += spare / 2;
        mr += spare - spare / 2;
    } else if (auto_l) {
        ml += spare;
    } else if (auto_r) {
        mr += spare;
    }

    int mx = x + ml;

    int cx = mx + pad_l + bw;
    int cy = my + pad_t + bw;
    int cw = box_w - outer_x;
    if (cw < 0) cw = 0;

    /* 显式高度：content-box 时要加上内边距与边框 */
    int total_h = 0;
    if (st->h > 0) total_h = st->box_sizing ? st->h : (st->h + outer_y);

    /* 背景必须在子内容之前铺底 */
    if (total_h > 0) {
        lx_paint_box(mx, my, box_w, total_h, st);
    }

    int child_h = 0;

    if (st->display == LX_FLEX || st->display == LX_GRID) {
        child_h = lx_flex_grid_layout(n, st, cx, cy, cw, draw);
    } else {
        child_h = lx_layout_children(n, st, cx, cy, cw, draw);
    }

    int box_h = child_h + outer_y;
    if (total_h > 0) {
        box_h = total_h;
    } else if (min_h > 0 && box_h < min_h) {
        box_h = min_h;
    }
    if (box_h < child_h + outer_y) box_h = child_h + outer_y;
    if (box_h < 0) box_h = 0;

    if (total_h <= 0) {
        lx_paint_box(mx, my, box_w, box_h, st);
    }

    /* 诊断：内容区宽度被压到几个像素时，文本会逐字符换行，
     * 一个几行的区块会膨胀到几千像素。这里直接打印罪魁的
     * 标签、class 与几何参数，避免靠猜测定位。 */
    if (draw && cw <= 8 && box_h > 400) {
        extern void kserial_puts(const char *s);
        extern void kserial_dec32(uint32_t v);
        const char *cls = lx_attr(n, "class");
        kserial_puts("[LX] narrow ");
        kserial_puts(n->tag ? n->tag : "?");
        kserial_puts(" class=");
        kserial_puts(cls ? cls : "-");
        kserial_puts(" cw=");
        kserial_dec32((uint32_t)cw);
        kserial_puts(" box_w=");
        kserial_dec32((uint32_t)box_w);
        kserial_puts(" aw=");
        kserial_dec32((uint32_t)aw);
        kserial_puts(" pad=");
        kserial_dec32((uint32_t)outer_x);
        kserial_puts("\r\n");
    }

    /* 链接热区：<a href> 的整块区域（只在绘制遍登记，避免测量遍重复） */
    if (draw && n->tag && lx_strcaseeq(n->tag, "a")) {
        const char *href = lx_attr(n, "href");
        if (href && href[0]) {
            lx_link_add(mx, my - g_scroll, box_w, box_h, href);
        }
    }

    return box_h + mt + mb;
}

static int lx_layout_element(JsDomNode *n, const struct LxStyle *st,
                             int x, int y, int avail_w, int draw) {
    return lx_layout_element_ex(n, st, x, y, avail_w, draw, 0);
}

/* 子节点布局：文本与 inline 走行内流，块级递归。 */
static int lx_layout_children(JsDomNode *n, const struct LxStyle *st,
                              int cx, int cy, int cw, int draw) {
    int y = cy;
    struct LxFlow flow;
    flow.active = 0;
    int line_h = st->line_px > 0 ? st->line_px : st->font_px;

    for (JsDomNode *c = n->first; c; c = c->next) {
        if (c->type == JS_NODE_TEXT && c->text) {
            if (!flow.active) {
                lx_flow_begin(&flow, cx, y, cw, line_h, st->text_align);
            }
            lx_flow_text(&flow, c->text, st, draw);
            continue;
        }
        if (c->type != JS_NODE_ELEMENT || !c->tag) continue;

        struct LxStyle cs;
        lx_compute_style(c, st, &cs);
        if (cs.display == LX_NONE) continue;

        if (cs.display == LX_INLINE) {
            if (!flow.active) {
                lx_flow_begin(&flow, cx, y, cw, line_h, st->text_align);
            }
            lx_flow_inline_node(&flow, c, &cs, draw);
            if (c->tag && lx_strcaseeq(c->tag, "a")) {
                const char *href = lx_attr(c, "href");
                if (href && href[0]) {
                    /* inline 链接：用当前行的高度做一个近似热区 */
                    lx_link_add(flow.x0, flow.line_top - g_scroll,
                                cw, line_h, href);
                }
            }
            continue;
        }

        if (flow.active) {
            int bottom = flow.bottom;
            lx_flow_end(&flow);
            flow.active = 0;
            y = bottom;
        }

        if (cs.pos == 3) {
            /* fixed：脱离文档流，登记后由 render 统一贴视口绘制 */
            lx_fixed_add(c, &cs);
            continue;
        }

        if (cs.pos == 2) {
            /* 绝对定位：相对父内容区左上角，脱离文档流 */
            int ax = cx + cs.left;
            int ay = y + cs.top;
            int aw2 = cs.w > 0 ? cs.w : (cw - cs.left - cs.right);
            if (aw2 < 0) aw2 = 0;
            lx_layout_element(c, &cs, ax, ay, aw2, draw);
            continue;
        }

        y += lx_layout_element(c, &cs, cx, y, cw, draw);
    }

    if (flow.active) {
        int bottom = flow.bottom;
        lx_flow_end(&flow);
        flow.active = 0;
        y = bottom;
    }

    int h = y - cy;
    return h > 0 ? h : 0;
}

/* ============================================================
 * flex / grid
 * ============================================================ */

struct LxItem {
    JsDomNode *node;
    struct LxStyle st;
    int w;
    int h;
};

int lx_flex_grid_layout(JsDomNode *n, const struct LxStyle *st,
                        int cx, int cy, int cw, int draw) {
    struct LxItem items[48];
    int cnt = 0;

    for (JsDomNode *c = n->first; c && cnt < 48; c = c->next) {
        if (c->type != JS_NODE_ELEMENT || !c->tag) continue;
        lx_compute_style(c, st, &items[cnt].st);
        if (items[cnt].st.display == LX_NONE) continue;
        if (items[cnt].st.pos == 3) {
            /* fixed 子项不参与 flex 分配，登记到视口层 */
            lx_fixed_add(c, &items[cnt].st);
            continue;
        }
        items[cnt].node = c;
        items[cnt].w = 0;
        items[cnt].h = 0;
        cnt++;
    }
    if (cnt == 0) return 0;

    if (st->display == LX_GRID) {
        int gap = st->gap;
        int cols = st->grid_cols > 0 ? st->grid_cols : 1;

        /* repeat(auto-fit, minmax(N,1fr))：列数由容器宽度决定 */
        if (st->grid_auto && st->grid_min > 0) {
            cols = (cw + gap) / (st->grid_min + gap);
            if (cols < 1) cols = 1;
        }
        if (cols > cnt) cols = cnt;
        if (cols < 1) cols = 1;
        int colw = (cw - gap * (cols - 1)) / cols;
        if (colw < 0) colw = 0;

        int y = cy;
        for (int i = 0; i < cnt; i += cols) {
            int row_h = 0;
            int row_cnt = (cnt - i < cols) ? (cnt - i) : cols;

            for (int k = 0; k < row_cnt; k++) {
                struct LxStyle *s = &items[i + k].st;
                int ml = lx_mar_px(s->mar[3]);
                int w = colw - ml - lx_mar_px(s->mar[1]);
                if (w < 0) w = 0;
                int h = lx_layout_element(items[i + k].node, s,
                                          cx + k * (colw + gap) + ml,
                                          y + lx_mar_px(s->mar[0]), w, 0);
                if (h > row_h) row_h = h;
            }

            if (draw) {
                for (int k = 0; k < row_cnt; k++) {
                    struct LxStyle *s = &items[i + k].st;
                    int ml = lx_mar_px(s->mar[3]);
                    int w = colw - ml - lx_mar_px(s->mar[1]);
                    if (w < 0) w = 0;
                    lx_layout_element(items[i + k].node, s,
                                      cx + k * (colw + gap) + ml,
                                      y + lx_mar_px(s->mar[0]), w, 1);
                }
            }
            y += row_h;
            if (i + cols < cnt) y += gap;
        }
        return y - cy;
    }

    int gap = st->gap;
    int vertical = (st->flex_dir == 1);

    if (vertical) {
        int y = cy;
        for (int i = 0; i < cnt; i++) {
            struct LxStyle *s = &items[i].st;
            int ml = lx_mar_px(s->mar[3]);
            int w = (s->w > 0) ? s->w : (cw - ml - lx_mar_px(s->mar[1]));
            if (w < 0) w = 0;
            int h = lx_layout_element(items[i].node, s, cx + ml,
                                      y + lx_mar_px(s->mar[0]), w, draw);
            y += h + gap;
        }
        if (cnt > 0) y -= gap;
        return y - cy;
    }

    /* row：先算每项宽度（flex-basis 优先），再按 flex-grow 分配剩余空间 */
    int total = 0;
    int grow_total = 0;
    for (int i = 0; i < cnt; i++) {
        struct LxStyle *s = &items[i].st;
        int ml = lx_mar_px(s->mar[3]);
        int mr = lx_mar_px(s->mar[1]);
        int w;
        if (s->basis > 0) {
            w = s->basis;
        } else if (s->basis < 0) {
            w = (cw - ml - mr) * (-s->basis) / 100;
        } else if (s->w > 0) {
            w = s->w;
        } else if (s->w_pct > 0) {
            w = (cw - ml - mr) * s->w_pct / 100;
        } else {
            w = lx_intrinsic_width(items[i].node, s, 0);
        }
        if (w < 0) w = 0;
        items[i].w = w;
        total += w + ml + mr;
        if (s->grow > 0) grow_total += s->grow;
    }

    int gaps = gap * (cnt - 1);
    int free_w = cw - total - gaps;
    if (free_w < 0) free_w = 0;

    if (grow_total > 0 && free_w > 0) {
        for (int i = 0; i < cnt; i++) {
            if (items[i].st.grow > 0) {
                items[i].w += free_w * items[i].st.grow / grow_total;
            }
        }
    }

    int used = gaps;
    for (int i = 0; i < cnt; i++) {
        used += items[i].w + lx_mar_px(items[i].st.mar[1]) +
                lx_mar_px(items[i].st.mar[3]);
    }
    int spare = cw - used;
    if (spare < 0) spare = 0;

    int start_off = 0;
    int extra = 0;
    if (st->justify == LX_JUSTIFY_CENTER) {
        start_off = spare / 2;
    } else if (st->justify == LX_JUSTIFY_END) {
        start_off = spare;
    } else if (st->justify == LX_JUSTIFY_BETWEEN && cnt > 1) {
        extra = spare / (cnt - 1);
    } else if (st->justify == LX_JUSTIFY_AROUND && cnt > 0) {
        start_off = spare / (cnt * 2);
        extra = spare / cnt;
    }

    int x = cx + start_off;
    int max_h = 0;
    for (int i = 0; i < cnt; i++) {
        struct LxStyle *s = &items[i].st;
        int h = lx_layout_element(items[i].node, s, x + lx_mar_px(s->mar[3]),
                                  cy + lx_mar_px(s->mar[0]), items[i].w, 0);
        items[i].h = h;
        if (h > max_h) max_h = h;
        x += items[i].w + lx_mar_px(s->mar[1]) + lx_mar_px(s->mar[3]) +
             gap + extra;
    }

    int content_h = st->h > 0 ? st->h : max_h;

    if (draw) {
        x = cx + start_off;
        for (int i = 0; i < cnt; i++) {
            struct LxStyle *s = &items[i].st;
            int mt = lx_mar_px(s->mar[0]);
            int iy = cy + mt;
            int stretch = 0;
            if (st->align == LX_ALIGN_STRETCH) {
                stretch = content_h - mt - lx_mar_px(s->mar[2]);
                if (stretch < 0) stretch = 0;
            } else if (st->align == LX_ALIGN_CENTER) {
                iy += (content_h - items[i].h) / 2;
            } else if (st->align == LX_ALIGN_END) {
                iy += (content_h - items[i].h);
            }
            lx_layout_element_ex(items[i].node, s,
                                 x + lx_mar_px(s->mar[3]), iy,
                                 items[i].w, 1, stretch);
            x += items[i].w + lx_mar_px(s->mar[1]) + lx_mar_px(s->mar[3]) +
                 gap + extra;
        }
    }

    return content_h;
}

/* ============================================================
 * 对外入口
 * ============================================================ */

int html_layout_render(struct JsDom *dom, int x, int y, int w, int h,
                       int scroll, int draw, struct LxResult *out) {
    g_vx = x;
    g_vy = y;
    g_vw = w;
    g_vh = h;
    g_scroll = scroll;
    g_draw = draw;
    g_content_h = 0;
    g_link_count = 0;
    g_fixed_count = 0;

    /* 媒体查询与 vh/vw 必须以浏览器内容区为准，而不是屏幕分辨率：
     * 窗口比屏幕窄，用屏幕宽度会让 lg:/xl: 断点提前生效，整页错位。
     * 尺寸变化时重新求值一次规则表。 */
    if (w > 0 && h > 0 && (w != g_media_w || h != g_media_h)) {
        g_media_w = w;
        g_media_h = h;
        lx_reparse_css();
    }

    if (out) {
        out->content_h = 0;
        out->content_w = 0;
        out->bg_set = 0;
        out->bg = 0xFFFFFF;
    }
    if (!dom || !dom->body) return -1;

    /* 深浅色主题由 <html class="dark"> 决定：变量表里 :root 与 .dark
     * 会给出两套值，主题变化时必须重新解析 CSS。 */
    {
        int dark = 0;
        const char *cls = dom->html ? lx_attr(dom->html, "class") : 0;
        if (cls && lx_find_word(cls, "dark") >= 0) dark = 1;
        if (dark != g_theme_dark) {
            g_theme_dark = dark;
            lx_reparse_css();
        }
    }

    struct LxStyle root;
    lx_style_unset(&root);
    root.display = LX_BLOCK;
    root.pos = 0;
    root.flex_dir = 0;
    root.justify = LX_JUSTIFY_START;
    root.align = LX_ALIGN_STRETCH;
    root.grow = 0;
    root.font_px = 16;
    root.line_px = 19;
    root.bold = 0;
    root.color = 0x1A1A1A;
    root.bg = -1;
    root.radius = 0;
    root.border_w = 0;
    root.border_c = 0x888888;
    root.w = 0; root.w_pct = 0;
    root.h = 0; root.h_pct = 0;
    root.min_w = 0; root.max_w = 0;
    root.gap = 0;
    root.grid_cols = 0;
    root.text_align = 0;
    root.left = root.right = root.top = root.bottom = 0;
    for (int i = 0; i < 4; i++) { root.pad[i] = 0; root.mar[i] = 0; }

    struct LxStyle htmls;
    lx_compute_style(dom->html, &root, &htmls);
    struct LxStyle bodys;
    lx_compute_style(dom->body, &htmls, &bodys);

    int body_bg = (bodys.bg >= 0) ? bodys.bg : htmls.bg;
    if (body_bg >= 0) {
        if (out) {
            out->bg_set = 1;
            out->bg = (uint32_t)body_bg;
        }
        if (draw) {
            vbe_fill_rect((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h,
                          (uint32_t)body_bg);
        }
    }

    int cx = x + bodys.mar[3] + bodys.pad[3] + bodys.border_w;
    int cy = y + bodys.mar[0] + bodys.pad[0] + bodys.border_w;
    int cw = w - bodys.mar[1] - bodys.mar[3] - bodys.pad[1] - bodys.pad[3] -
             2 * bodys.border_w;
    if (cw < 0) cw = 0;

    if (bodys.display == LX_FLEX || bodys.display == LX_GRID) {
        g_content_h = lx_flex_grid_layout(dom->body, &bodys, cx, cy, cw, draw);
    } else {
        g_content_h = lx_layout_children(dom->body, &bodys, cx, cy, cw, draw);
    }

    if (draw) {
        /* 固定定位层最后绘制：导航栏、Cookie 提示条压在内容之上 */
        lx_fixed_layout();

        /* 版面诊断：只在内容总高异常时输出（正常页面不刷屏）。
         * 打印 body 与 main 的直接子块高度，直接指出哪个区块撑爆了版面。 */
        {
            extern void kserial_puts(const char *s);
            extern void kserial_dec32(uint32_t v);
            if (g_content_h > 20000) {
            kserial_puts("[LX] body blocks:");
            int yy = cy;
            int shown = 0;
            for (JsDomNode *c = dom->body->first; c && shown < 10; c = c->next) {
                if (c->type != JS_NODE_ELEMENT || !c->tag) continue;
                struct LxStyle cs;
                lx_compute_style(c, &bodys, &cs);
                if (cs.display == LX_NONE) continue;
                int h = lx_layout_element(c, &cs, cx, yy, cw, 0);
                kserial_puts(" ");
                kserial_puts(c->tag);
                kserial_puts("=");
                kserial_dec32((uint32_t)(h < 0 ? 0 : h));
                yy += h;
                shown++;
            }
            kserial_puts("\r\n");

            /* 再深一层：main 的子块。页面主体膨胀时，这一行能直接
             * 指出是哪个 section 把高度撑爆的。 */
            for (JsDomNode *c = dom->body->first; c; c = c->next) {
                if (c->type != JS_NODE_ELEMENT || !c->tag) continue;
                if (!lx_strcaseeq(c->tag, "main")) continue;

                struct LxStyle ms;
                lx_compute_style(c, &bodys, &ms);
                int ml = lx_mar_px(ms.mar[3]);
                int mw = cw - ml - lx_mar_px(ms.mar[1]);
                if (mw < 0) mw = 0;

                kserial_puts("[LX] main blocks:");
                int yy2 = 0;
                int shown2 = 0;
                for (JsDomNode *k = c->first; k && shown2 < 8; k = k->next) {
                    if (k->type != JS_NODE_ELEMENT || !k->tag) continue;
                    struct LxStyle ks;
                    lx_compute_style(k, &ms, &ks);
                    if (ks.display == LX_NONE) continue;
                    int h = lx_layout_element(k, &ks, cx + ml, yy2, mw, 0);
                    kserial_puts(" ");
                    kserial_puts(k->tag);
                    kserial_puts("[");
                    {
                        char tmp[32];
                        int lim = 0;
                        const char *kc = lx_attr(k, "class");
                        if (kc) {
                            while (kc[lim] && lim < 31) {
                                tmp[lim] = kc[lim];
                                lim++;
                            }
                        }
                        tmp[lim] = '\0';
                        kserial_puts(tmp);
                    }
                    kserial_puts("]=");
                    kserial_dec32((uint32_t)(h < 0 ? 0 : h));
                    yy2 += h;
                    shown2++;
                }
                kserial_puts("\r\n");
                break;
            }
            }
        }
    }

    if (out) {
        out->content_h = g_content_h + (cy - y);
        out->content_w = cw;
    }
    return 0;
}
