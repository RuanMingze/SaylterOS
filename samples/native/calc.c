/* ============================================================
 * calc.c - ring3 桌面计算器（Track 03：独立进程 GUI 应用）
 * ------------------------------------------------------------
 * 这是第一个不跑在内核里的图形应用：
 *
 *   process_create  -> 独立 PML4 / 独立用户栈 / 固定配额
 *   SYS_GUI_WIN_OPEN  向桌面申请窗口（标题 + 内容区尺寸）
 *   SYS_WIN_SURFACE   取得内容区的离屏表面（物理页映射进本进程）
 *   SYS_TEXT_DRAW     文字交给系统用桌面同一套矢量字体渲染
 *   SYS_WIN_COMMIT    把画好的像素提交给桌面合成
 *   SYS_GUI_EVENT     取键盘 / 鼠标 / 关闭 / 尺寸变化事件
 *
 * 分工与 Windows 一致：
 *   - 矩形这类纯色块应用自己写像素（DX 式离屏表面）；
 *   - 文字不应用自带字模，改由系统渲染（对应 GDI TextOut），
 *     因此窗口里的数字与桌面标题栏是同一套字形。
 *
 * 布局完全弹性：按钮网格按内容区宽高等分，窗口缩放后重新排版，
 * 字号随格子尺寸缩放并带上下限保护，不出现"右边下面是空的"。
 *
 * 计算逻辑与 samples/calc3.slyz3 保持一致（64 位整数、除零进
 * Error 态、下一次输入数字自动恢复），两条实现互为对照。
 * ============================================================ */

#include <stdint.h>
#include "saylter_syscall.h"

/* ============================================================
 * 系统调用
 * ------------------------------------------------------------
 * int 0x80 约定：rax = 调用号，rdi/rsi/rdx/r10/r8/r9 = 参数。
 * ============================================================ */

static inline uint64_t calc_sys4(uint64_t nr, uint64_t a, uint64_t b,
                                 uint64_t c, uint64_t d) {
    register uint64_t rax __asm__("rax") = nr;
    register uint64_t rdi __asm__("rdi") = a;
    register uint64_t rsi __asm__("rsi") = b;
    register uint64_t rdx __asm__("rdx") = c;
    register uint64_t r10 __asm__("r10") = d;

    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
                      : "rcx", "r11", "memory");
    return rax;
}

static inline uint64_t calc_sys1(uint64_t nr, uint64_t a) {
    return calc_sys4(nr, a, 0, 0, 0);
}

static void calc_exit(int code) {
    calc_sys1(SYS_EXIT, (uint64_t)(int64_t)code);
    for (;;) {
        __asm__ volatile ("pause");
    }
}

static void calc_yield(void) {
    calc_sys4(SYS_YIELD, 0, 0, 0, 0);
}

/* ============================================================
 * 主题色：与 SLYZ 版计算器的出厂深色配色一致
 * ============================================================ */

#define C_BG      0x0B1017u
#define C_FIELD   0x0C141Eu
#define C_BORDER  0x2B3949u
#define C_TEXT    0xE9EFF7u
#define C_BTN     0x1B2532u
#define C_ACCENT  0x2F6FE0u
#define C_ERR     0x7F1D1Du
#define C_WHITE   0xFFFFFFu

/* ============================================================
 * 表面与几何
 * ------------------------------------------------------------
 * 所有几何量在 layout() 里按当前内容区尺寸重新计算，绘制与命中
 * 测试都只读这些变量，保证"看见的布局"和"点击的判定"永远一致。
 * ============================================================ */

static uint32_t *g_px;          /* 表面起点（本进程虚拟地址） */
static int       g_w;
static int       g_h;
static int       g_pitch_px;    /* 每行像素数 */

static int g_margin;            /* 外边距 */
static int g_gap;               /* 按钮间距 */
static int g_bw;                /* 按钮宽 */
static int g_bh;                /* 按钮高 */
static int g_bx;                /* 网格起点 X */
static int g_by;                /* 网格起点 Y */
static int g_disp_h;            /* 显示区高度 */

static void fill_rect(int x, int y, int w, int h, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > g_w) x1 = g_w;
    if (y1 > g_h) y1 = g_h;
    if (x1 <= x0 || y1 <= y0) return;

    for (int row = y0; row < y1; row++) {
        uint32_t *dst = &g_px[row * g_pitch_px + x0];
        for (int col = x0; col < x1; col++) *dst++ = color;
    }
}

static void frame_rect(int x, int y, int w, int h, uint32_t color, int t) {
    if (t <= 0 || w <= 0 || h <= 0) return;
    fill_rect(x, y, w, t, color);
    fill_rect(x, y + h - t, w, t, color);
    fill_rect(x, y, t, h, color);
    fill_rect(x + w - t, y, t, h, color);
}

/* 提亮百分比：hover 反馈用，整数运算，不引入浮点。 */
static uint32_t lighten(uint32_t c, int pct) {
    uint32_t r = (c >> 16) & 0xFFu;
    uint32_t g = (c >> 8) & 0xFFu;
    uint32_t b = c & 0xFFu;
    r += (255u - r) * (uint32_t)pct / 100u;
    g += (255u - g) * (uint32_t)pct / 100u;
    b += (255u - b) * (uint32_t)pct / 100u;
    return (r << 16) | (g << 8) | b;
}

/* ============================================================
 * 系统文本渲染
 * ------------------------------------------------------------
 * 应用不携带字模：把字符串、位置、字符格尺寸与对齐方式交给内核，
 * 由桌面字体引擎渲染进本进程的表面。align: 0 左 / 1 中 / 2 右。
 * ============================================================ */

static long sys_text(int x, int y, const char *s, int cw, int ch,
                     int align, int max_w, uint32_t color) {
    struct SaylterTextDraw d;
    for (uint32_t i = 0; i < (uint32_t)sizeof(d); i++) ((uint8_t *)&d)[i] = 0;

    d.x = x;
    d.y = y;
    d.color = color & 0x00FFFFFFu;
    d.cell_w = (uint32_t)cw;
    d.cell_h = (uint32_t)ch;
    d.align = align;
    d.max_w = max_w;

    int n = 0;
    while (s[n] && n < SAYLTER_GUI_TEXT_MAX - 1) {
        d.text[n] = s[n];
        n++;
    }
    d.text_len = (uint32_t)n;

    return (long)calc_sys1(SYS_TEXT_DRAW, (uint64_t)(uintptr_t)&d);
}

/* ============================================================
 * 计算器状态机（与 calc3.slyz3 一一对应）
 * ============================================================ */

static const char *const g_labels[20] = {
    "C", "+/-", "%", "/",
    "7", "8", "9", "*",
    "4", "5", "6", "-",
    "1", "2", "3", "+",
    "0", ".", "<", "="
};

static int64_t  g_acc;
static char     g_cur[17];
static int      g_op;        /* 0 无 / 1 + / 2 - / 3 * / 4 / */
static int      g_fresh;
static int      g_err;
static int      g_dirty = 1;
static int      g_hover = -1;

static int str_len(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static int str_eq(const char *a, const char *b) {
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static int64_t str_to_i64(const char *s, int *ok) {
    int i = 0;
    int neg = 0;
    int64_t v = 0;
    int any = 0;

    if (s[0] == '-') { neg = 1; i = 1; }
    for (; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') { *ok = 0; return 0; }
        /* 溢出保护：留出余量，宁可显示 Err 也不回绕。 */
        if (v > 922337203685477580LL) { *ok = 0; return 0; }
        v = v * 10 + (s[i] - '0');
        any = 1;
    }
    *ok = any;
    return neg ? -v : v;
}

static void i64_to_str(int64_t v, char *out) {
    char tmp[24];
    int n = 0;
    int neg = 0;
    uint64_t u;

    if (v < 0) { neg = 1; u = (uint64_t)(-v); } else { u = (uint64_t)v; }

    do {
        tmp[n++] = (char)('0' + (int)(u % 10u));
        u /= 10u;
    } while (u && n < 23);

    int k = 0;
    if (neg) out[k++] = '-';
    while (n > 0) out[k++] = tmp[--n];
    out[k] = '\0';
}

static void reset_all(void) {
    g_acc = 0;
    g_cur[0] = '0';
    g_cur[1] = '\0';
    g_op = 0;
    g_fresh = 1;
    g_err = 0;
    g_dirty = 1;
}

static void input_text(const char *s) {
    if (g_err) reset_all();
    if (g_fresh) {
        g_cur[0] = '\0';
        g_fresh = 0;
    }
    if (str_len(g_cur) < 16) {
        int n = str_len(g_cur);
        int m = 0;
        while (s[m] && n + m < 16) {
            g_cur[n + m] = s[m];
            m++;
        }
        g_cur[n + m] = '\0';
    }
    g_dirty = 1;
}

static void apply(void) {
    if (g_err) return;

    int ok = 0;
    int64_t v = str_to_i64(g_cur, &ok);
    if (!ok) {
        g_err = 1;
        g_cur[0] = 'E'; g_cur[1] = 'r'; g_cur[2] = 'r'; g_cur[3] = '\0';
        g_op = 0;
        g_fresh = 1;
        g_dirty = 1;
        return;
    }

    if (g_op == 1) {
        g_acc = g_acc + v;
    } else if (g_op == 2) {
        g_acc = g_acc - v;
    } else if (g_op == 3) {
        g_acc = g_acc * v;
    } else if (g_op == 4) {
        if (v == 0) {
            g_err = 1;
            g_cur[0] = 'E'; g_cur[1] = 'r'; g_cur[2] = 'r'; g_cur[3] = '\0';
            g_op = 0;
            g_fresh = 1;
            g_dirty = 1;
            return;
        }
        g_acc = g_acc / v;
    } else {
        g_acc = v;
    }

    g_op = 0;
    i64_to_str(g_acc, g_cur);
    g_fresh = 1;
    g_dirty = 1;
}

static void press(int idx) {
    if (idx < 0 || idx >= 20) return;

    const char *lab = g_labels[idx];

    if (str_eq(lab, "C")) { reset_all(); return; }

    if (str_eq(lab, "+/-")) {
        int ok = 0;
        int64_t v = str_to_i64(g_cur, &ok);
        if (ok) i64_to_str(-v, g_cur);
        g_fresh = 0;
        g_dirty = 1;
        return;
    }

    if (str_eq(lab, "%")) {
        int ok = 0;
        int64_t v = str_to_i64(g_cur, &ok);
        if (ok) i64_to_str(v / 100, g_cur);
        g_fresh = 0;
        g_dirty = 1;
        return;
    }

    if (str_eq(lab, "/")) { apply(); g_op = 4; g_fresh = 1; g_dirty = 1; return; }
    if (str_eq(lab, "*")) { apply(); g_op = 3; g_fresh = 1; g_dirty = 1; return; }
    if (str_eq(lab, "-")) { apply(); g_op = 2; g_fresh = 1; g_dirty = 1; return; }
    if (str_eq(lab, "+")) { apply(); g_op = 1; g_fresh = 1; g_dirty = 1; return; }
    if (str_eq(lab, "=")) { apply(); return; }
    if (str_eq(lab, ".")) { return; }

    if (str_eq(lab, "<")) {
        int n = str_len(g_cur);
        if (n > 1) {
            g_cur[n - 1] = '\0';
        } else {
            g_cur[0] = '0';
            g_cur[1] = '\0';
        }
        g_fresh = 0;
        g_dirty = 1;
        return;
    }

    input_text(lab);
}

static void press_key(int ch) {
    if (ch >= '0' && ch <= '9') {
        char s[2];
        s[0] = (char)ch;
        s[1] = '\0';
        input_text(s);
        return;
    }
    if (ch == '+') { apply(); g_op = 1; g_fresh = 1; g_dirty = 1; return; }
    if (ch == '-') { apply(); g_op = 2; g_fresh = 1; g_dirty = 1; return; }
    if (ch == '*') { apply(); g_op = 3; g_fresh = 1; g_dirty = 1; return; }
    if (ch == '/') { apply(); g_op = 4; g_fresh = 1; g_dirty = 1; return; }
    if (ch == 13 || ch == '=') { apply(); return; }
    if (ch == 8 || ch == 127) {
        int n = str_len(g_cur);
        if (n > 1) {
            g_cur[n - 1] = '\0';
        } else {
            g_cur[0] = '0';
            g_cur[1] = '\0';
        }
        g_fresh = 0;
        g_dirty = 1;
        return;
    }
    if (ch == 'c' || ch == 'C') { reset_all(); return; }
}

/* ============================================================
 * 弹性布局
 * ------------------------------------------------------------
 * 规则与 CSS grid 一致：
 *   按钮列宽 = (内容宽 - 2*外边距 - 3*间距) / 4
 *   按钮行高 = (内容高 - 显示区 - 边距 - 4*间距) / 5
 * 字号 = 格子尺寸的一半，带上下限，保证小窗口不糊、大窗口不撑破。
 * ============================================================ */

static void layout(void) {
    g_margin = g_w / 28;
    if (g_margin < 10) g_margin = 10;
    if (g_margin > 24) g_margin = 24;

    g_gap = g_margin / 2;
    if (g_gap < 6) g_gap = 6;
    if (g_gap > 14) g_gap = 14;

    g_disp_h = g_h / 6;
    if (g_disp_h < 72) g_disp_h = 72;
    if (g_disp_h > 130) g_disp_h = 130;

    int top = g_margin + g_disp_h + g_margin;
    int avail_w = g_w - 2 * g_margin - 3 * g_gap;
    int avail_h = g_h - top - g_margin - 4 * g_gap;
    if (avail_w < 4) avail_w = 4;
    if (avail_h < 5) avail_h = 5;

    g_bw = avail_w / 4;
    g_bh = avail_h / 5;
    g_bx = g_margin;
    g_by = top;

    if (g_bw < 24) g_bw = 24;
    if (g_bh < 20) g_bh = 20;
}

/* 命中测试：与 layout() 使用同一组几何量，保证点击与视觉一致。 */
static int hit(int px, int py) {
    if (px < g_bx || py < g_by) return -1;

    int step_x = g_bw + g_gap;
    int step_y = g_bh + g_gap;
    int lx = px - g_bx;
    int ly = py - g_by;
    int col = lx / step_x;
    int row = ly / step_y;

    if (col > 3 || row > 4) return -1;
    if (lx % step_x >= g_bw || ly % step_y >= g_bh) return -1;

    return row * 4 + col;
}

/* ============================================================
 * 绘制
 * ============================================================ */

static void commit_button(int i) {
    int col = i % 4;
    int row = i / 4;
    int x = g_bx + col * (g_bw + g_gap);
    int y = g_by + row * (g_bh + g_gap);
    calc_sys4(SYS_WIN_COMMIT, (uint64_t)x, (uint64_t)y,
              (uint64_t)g_bw, (uint64_t)g_bh);
}

static void draw_button(int i) {
    int col = i % 4;
    int row = i / 4;
    int x = g_bx + col * (g_bw + g_gap);
    int y = g_by + row * (g_bh + g_gap);

    uint32_t bg = C_BTN;
    if (col == 3) bg = C_ACCENT;
    if (i == 0) bg = C_ERR;
    if (i == g_hover) bg = lighten(bg, 14);

    fill_rect(x, y, g_bw, g_bh, bg);

    int ch = g_bh / 2;
    if (ch < 12) ch = 12;
    if (ch > 30) ch = 30;
    int cw = ch / 2;
    if (cw < 6) cw = 6;

    uint32_t fg = (col == 3) ? C_WHITE : C_TEXT;
    sys_text(x, y + (g_bh - ch) / 2, g_labels[i], cw, ch, 1, g_bw, fg);
}

static void draw_display(void) {
    int x = g_margin;
    int y = g_margin;
    int w = g_w - 2 * g_margin;
    int h = g_disp_h;

    fill_rect(x, y, w, h, C_FIELD);
    frame_rect(x, y, w, h, C_BORDER, 1);

    int ch = h * 3 / 5;
    if (ch < 18) ch = 18;
    if (ch > 64) ch = 64;
    int cw = ch / 2;
    if (cw < 8) cw = 8;

    sys_text(x + 10, y + (h - ch) / 2, g_cur, cw, ch, 2, w - 20, C_TEXT);
}

static void draw(void) {
    fill_rect(0, 0, g_w, g_h, C_BG);
    draw_display();
    for (int i = 0; i < 20; i++) draw_button(i);
}

static void commit_all(void) {
    calc_sys4(SYS_WIN_COMMIT, 0, 0, (uint64_t)g_w, (uint64_t)g_h);
}

/* ============================================================
 * 入口
 * ============================================================ */

__attribute__((section(".text._start"), noreturn))
void _start(void) {
    struct SaylterWinOpen open;
    struct SaylterSurface surf;
    struct SaylterGuiEvent ev;

    for (uint32_t i = 0; i < (uint32_t)sizeof(open); i++) ((uint8_t *)&open)[i] = 0;
    open.width = 420;
    open.height = 560;
    const char *title = "Calculator";
    int t = 0;
    while (title[t] && t < SAYLTER_GUI_TITLE_MAX - 1) {
        open.title[t] = title[t];
        t++;
    }
    open.title[t] = '\0';

    if ((int64_t)calc_sys1(SYS_GUI_WIN_OPEN, (uint64_t)(uintptr_t)&open) < 0) {
        calc_exit(1);
    }

    for (uint32_t i = 0; i < (uint32_t)sizeof(surf); i++) ((uint8_t *)&surf)[i] = 0;
    if ((int64_t)calc_sys1(SYS_WIN_SURFACE, (uint64_t)(uintptr_t)&surf) < 0) {
        calc_exit(2);
    }

    g_px = (uint32_t *)(uintptr_t)surf.va;
    g_w = (int)surf.width;
    g_h = (int)surf.height;
    g_pitch_px = (int)(surf.pitch / 4u);

    reset_all();
    layout();
    draw();
    commit_all();

    for (;;) {
        int had_event = 0;

        while ((int64_t)calc_sys1(SYS_GUI_EVENT, (uint64_t)(uintptr_t)&ev) > 0) {
            had_event = 1;

            if (ev.type == SAYLTER_GUI_EV_BUTTON) {
                if (ev.a == 1) press(hit(ev.b, ev.c));
            } else if (ev.type == SAYLTER_GUI_EV_KEY) {
                if (ev.a == 27) {
                    calc_sys1(SYS_GUI_WIN_CLOSE, 0);
                    calc_exit(0);
                }
                press_key(ev.a);
            } else if (ev.type == SAYLTER_GUI_EV_MOVE) {
                int hnow = (ev.a >= 0) ? hit(ev.a, ev.b) : -1;
                if (hnow != g_hover) {
                    int old = g_hover;
                    g_hover = hnow;
                    if (old >= 0) { draw_button(old); commit_button(old); }
                    if (hnow >= 0) { draw_button(hnow); commit_button(hnow); }
                }
            } else if (ev.type == SAYLTER_GUI_EV_CLOSE) {
                calc_exit(0);
            } else if (ev.type == SAYLTER_GUI_EV_RESIZE) {
                /* 内容区尺寸变了：重新申请表面（内核按新尺寸重建），
                 * 然后按新几何整体重排并重画。 */
                if ((int64_t)calc_sys1(SYS_WIN_SURFACE,
                                       (uint64_t)(uintptr_t)&surf) >= 0) {
                    g_px = (uint32_t *)(uintptr_t)surf.va;
                    g_w = (int)surf.width;
                    g_h = (int)surf.height;
                    g_pitch_px = (int)(surf.pitch / 4u);
                    layout();
                    g_hover = -1;
                    g_dirty = 1;
                }
            }
        }

        if (g_dirty) {
            draw();
            commit_all();
            g_dirty = 0;
        }

        if (!had_event) calc_yield();
    }
}
