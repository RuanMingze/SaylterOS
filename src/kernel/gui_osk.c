/* ============================================================
 * gui_osk.c - 嵌入式屏幕键盘（Win7 式右侧把手 + 底部浮层）
 * ------------------------------------------------------------
 * 交互约定：
 *   - 屏幕右侧常驻一个 30x104 的把手，点一下展开软键盘；
 *   - 展开后把手仍可见，再点一下收回；
 *   - 点击键盘空白处不会穿透到底层窗口；
 *   - 键位字符统一走 gui_key_inject()，与物理键盘完全同路径。
 *
 * 布局：固定 4 行、总宽 14 个键位单位；每行按键单位数由表决定，
 * 行内按键按单位宽度均分，因此不同页面/行数也能对齐到同一网格。
 * 面板宽度自适应屏幕，最大 840px，触摸目标不小于 44px。
 * ============================================================ */

#include <stdint.h>

#ifdef SAYLTER_MINI

#include "gui_internal.h"
#include "gui_osk.h"

#define OSK_ROWS     4
#define OSK_KEY_H    44
#define OSK_GAP      6
#define OSK_PAD      12
#define OSK_MAX_W    840

enum {
    OK_CHAR = 0,
    OK_SHIFT,
    OK_BACK,
    OK_ENTER,
    OK_SPACE,
    OK_PAGE,
    OK_LEFT,
    OK_RIGHT,
    OK_UP,
    OK_DOWN
};

struct OskKey {
    const char *label;
    char        code;
    uint8_t     kind;
    uint8_t     units;
};

struct OskRow {
    const struct OskKey *keys;
    int count;
    int units;
};

/* ---------------- 小写页 ---------------- */

static const struct OskKey g_row_l0[] = {
    { "1", '1', OK_CHAR, 1 }, { "2", '2', OK_CHAR, 1 },
    { "3", '3', OK_CHAR, 1 }, { "4", '4', OK_CHAR, 1 },
    { "5", '5', OK_CHAR, 1 }, { "6", '6', OK_CHAR, 1 },
    { "7", '7', OK_CHAR, 1 }, { "8", '8', OK_CHAR, 1 },
    { "9", '9', OK_CHAR, 1 }, { "0", '0', OK_CHAR, 1 },
    { "-", '-', OK_CHAR, 1 }, { ":", ':', OK_CHAR, 1 },
    { "Bksp", '\b', OK_BACK, 2 }
};

static const struct OskKey g_row_l1[] = {
    { "q", 'q', OK_CHAR, 1 }, { "w", 'w', OK_CHAR, 1 },
    { "e", 'e', OK_CHAR, 1 }, { "r", 'r', OK_CHAR, 1 },
    { "t", 't', OK_CHAR, 1 }, { "y", 'y', OK_CHAR, 1 },
    { "u", 'u', OK_CHAR, 1 }, { "i", 'i', OK_CHAR, 1 },
    { "o", 'o', OK_CHAR, 1 }, { "p", 'p', OK_CHAR, 1 },
    { "/", '/', OK_CHAR, 1 }, { ".", '.', OK_CHAR, 1 },
    { "Enter", '\r', OK_ENTER, 2 }
};

static const struct OskKey g_row_l2[] = {
    { "a", 'a', OK_CHAR, 1 }, { "s", 's', OK_CHAR, 1 },
    { "d", 'd', OK_CHAR, 1 }, { "f", 'f', OK_CHAR, 1 },
    { "g", 'g', OK_CHAR, 1 }, { "h", 'h', OK_CHAR, 1 },
    { "j", 'j', OK_CHAR, 1 }, { "k", 'k', OK_CHAR, 1 },
    { "l", 'l', OK_CHAR, 1 },
    { "@", '@', OK_CHAR, 1 }, { "_", '_', OK_CHAR, 1 },
    { "Shift", 0, OK_SHIFT, 3 }
};

static const struct OskKey g_row_l3[] = {
    { "123", 0, OK_PAGE, 2 },
    { "z", 'z', OK_CHAR, 1 }, { "x", 'x', OK_CHAR, 1 },
    { "c", 'c', OK_CHAR, 1 }, { "v", 'v', OK_CHAR, 1 },
    { "b", 'b', OK_CHAR, 1 }, { "n", 'n', OK_CHAR, 1 },
    { "m", 'm', OK_CHAR, 1 },
    { ",", ',', OK_CHAR, 1 }, { ".", '.', OK_CHAR, 1 },
    { "Space", ' ', OK_SPACE, 3 }
};

/* ---------------- 大写页 ---------------- */

static const struct OskKey g_row_u1[] = {
    { "Q", 'Q', OK_CHAR, 1 }, { "W", 'W', OK_CHAR, 1 },
    { "E", 'E', OK_CHAR, 1 }, { "R", 'R', OK_CHAR, 1 },
    { "T", 'T', OK_CHAR, 1 }, { "Y", 'Y', OK_CHAR, 1 },
    { "U", 'U', OK_CHAR, 1 }, { "I", 'I', OK_CHAR, 1 },
    { "O", 'O', OK_CHAR, 1 }, { "P", 'P', OK_CHAR, 1 },
    { "/", '/', OK_CHAR, 1 }, { ".", '.', OK_CHAR, 1 },
    { "Enter", '\r', OK_ENTER, 2 }
};

static const struct OskKey g_row_u2[] = {
    { "A", 'A', OK_CHAR, 1 }, { "S", 'S', OK_CHAR, 1 },
    { "D", 'D', OK_CHAR, 1 }, { "F", 'F', OK_CHAR, 1 },
    { "G", 'G', OK_CHAR, 1 }, { "H", 'H', OK_CHAR, 1 },
    { "J", 'J', OK_CHAR, 1 }, { "K", 'K', OK_CHAR, 1 },
    { "L", 'L', OK_CHAR, 1 },
    { "@", '@', OK_CHAR, 1 }, { "_", '_', OK_CHAR, 1 },
    { "Shift", 0, OK_SHIFT, 3 }
};

static const struct OskKey g_row_u3[] = {
    { "123", 0, OK_PAGE, 2 },
    { "Z", 'Z', OK_CHAR, 1 }, { "X", 'X', OK_CHAR, 1 },
    { "C", 'C', OK_CHAR, 1 }, { "V", 'V', OK_CHAR, 1 },
    { "B", 'B', OK_CHAR, 1 }, { "N", 'N', OK_CHAR, 1 },
    { "M", 'M', OK_CHAR, 1 },
    { ",", ',', OK_CHAR, 1 }, { ".", '.', OK_CHAR, 1 },
    { "Space", ' ', OK_SPACE, 3 }
};

/* ---------------- 符号页 ---------------- */

static const struct OskKey g_row_s0[] = {
    { "!", '!', OK_CHAR, 1 }, { "@", '@', OK_CHAR, 1 },
    { "#", '#', OK_CHAR, 1 }, { "$", '$', OK_CHAR, 1 },
    { "%", '%', OK_CHAR, 1 }, { "^", '^', OK_CHAR, 1 },
    { "&", '&', OK_CHAR, 1 }, { "*", '*', OK_CHAR, 1 },
    { "(", '(', OK_CHAR, 1 }, { ")", ')', OK_CHAR, 1 },
    { "_", '_', OK_CHAR, 1 }, { "+", '+', OK_CHAR, 1 },
    { "Bksp", '\b', OK_BACK, 2 }
};

static const struct OskKey g_row_s1[] = {
    { "`", '`', OK_CHAR, 1 }, { "~", '~', OK_CHAR, 1 },
    { "[", '[', OK_CHAR, 1 }, { "]", ']', OK_CHAR, 1 },
    { "{", '{', OK_CHAR, 1 }, { "}", '}', OK_CHAR, 1 },
    { "\\", '\\', OK_CHAR, 1 }, { "|", '|', OK_CHAR, 1 },
    { ";", ';', OK_CHAR, 1 }, { ":", ':', OK_CHAR, 1 },
    { "'", '\'', OK_CHAR, 1 }, { "\"", '"', OK_CHAR, 1 },
    { "Enter", '\r', OK_ENTER, 2 }
};

static const struct OskKey g_row_s2[] = {
    { "<", '<', OK_CHAR, 1 }, { ">", '>', OK_CHAR, 1 },
    { "=", '=', OK_CHAR, 1 }, { "+", '+', OK_CHAR, 1 },
    { "-", '-', OK_CHAR, 1 }, { "/", '/', OK_CHAR, 1 },
    { "?", '?', OK_CHAR, 1 }, { ",", ',', OK_CHAR, 1 },
    { ".", '.', OK_CHAR, 1 },
    { "ABC", 0, OK_PAGE, 2 },
    { "Space", ' ', OK_SPACE, 3 }
};

static const struct OskKey g_row_s3[] = {
    { "<", 0, OK_LEFT, 1 }, { "v", 0, OK_DOWN, 1 },
    { "^", 0, OK_UP, 1 }, { ">", 0, OK_RIGHT, 1 },
    { "&", '&', OK_CHAR, 1 }, { "%", '%', OK_CHAR, 1 },
    { "#", '#', OK_CHAR, 1 }, { "@", '@', OK_CHAR, 1 },
    { "!", '!', OK_CHAR, 1 }, { "*", '*', OK_CHAR, 1 },
    { "Space", ' ', OK_SPACE, 4 }
};

static const struct OskRow g_page_lower[OSK_ROWS] = {
    { g_row_l0, (int)(sizeof(g_row_l0) / sizeof(g_row_l0[0])), 14 },
    { g_row_l1, (int)(sizeof(g_row_l1) / sizeof(g_row_l1[0])), 14 },
    { g_row_l2, (int)(sizeof(g_row_l2) / sizeof(g_row_l2[0])), 14 },
    { g_row_l3, (int)(sizeof(g_row_l3) / sizeof(g_row_l3[0])), 14 }
};

static const struct OskRow g_page_upper[OSK_ROWS] = {
    { g_row_l0, (int)(sizeof(g_row_l0) / sizeof(g_row_l0[0])), 14 },
    { g_row_u1, (int)(sizeof(g_row_u1) / sizeof(g_row_u1[0])), 14 },
    { g_row_u2, (int)(sizeof(g_row_u2) / sizeof(g_row_u2[0])), 14 },
    { g_row_u3, (int)(sizeof(g_row_u3) / sizeof(g_row_u3[0])), 14 }
};

static const struct OskRow g_page_symbols[OSK_ROWS] = {
    { g_row_s0, (int)(sizeof(g_row_s0) / sizeof(g_row_s0[0])), 14 },
    { g_row_s1, (int)(sizeof(g_row_s1) / sizeof(g_row_s1[0])), 14 },
    { g_row_s2, (int)(sizeof(g_row_s2) / sizeof(g_row_s2[0])), 14 },
    { g_row_s3, (int)(sizeof(g_row_s3) / sizeof(g_row_s3[0])), 14 }
};

/* 0 = 小写，1 = 大写，2 = 符号 */
static int g_osk_open = 0;
static int g_osk_page = 0;

ui_rect gui_osk_handle_rect(void) {
    ui_rect r;
    r.w = 30;
    r.h = 104;
    r.x = gW - r.w - 4;
    r.y = (gH - r.h) / 2;
    return r;
}

ui_rect gui_osk_panel_rect(void) {
    int w = gW - 24;
    int h;
    ui_rect r;

    if (w > OSK_MAX_W) w = OSK_MAX_W;
    h = OSK_ROWS * OSK_KEY_H + (OSK_ROWS - 1) * OSK_GAP + OSK_PAD * 2;

    r.w = w;
    r.h = h;
    r.x = gW - 12 - w;
    r.y = gH - 12 - h;
    return r;
}

static const struct OskRow *osk_rows(void) {
    if (g_osk_page == 1) return g_page_upper;
    if (g_osk_page == 2) return g_page_symbols;
    return g_page_lower;
}

/* 行内按键矩形：按本行单位总数均分可用宽度。 */
static ui_rect osk_key_rect(const ui_rect *panel, const struct OskRow *row,
                            int index, int *x_cursor) {
    const struct OskKey *k = &row->keys[index];
    int inner = panel->w - OSK_PAD * 2;
    int gaps = (row->count - 1) * OSK_GAP;
    int unit = (inner - gaps) / row->units;
    ui_rect r;

    if (unit < 24) unit = 24;

    r.x = *x_cursor;
    r.y = 0;
    r.w = unit * k->units + (k->units - 1) * OSK_GAP;
    r.h = OSK_KEY_H;

    *x_cursor = r.x + r.w + OSK_GAP;
    return r;
}

static uint32_t osk_key_fill(const struct OskKey *k, int hot) {
    if (k->kind == OK_SHIFT || k->kind == OK_PAGE || k->kind == OK_ENTER ||
        k->kind == OK_BACK) {
        return hot ? C_ACCENT2 : C_PANEL3;
    }
    return hot ? C_HOVER : C_PANEL2;
}

static void osk_draw_key(const ui_rect *panel, const struct OskRow *row,
                         int index, int *x_cursor, int y) {
    const struct OskKey *k = &row->keys[index];
    ui_rect r = osk_key_rect(panel, row, index, x_cursor);
    int hot;
    int n = 0;
    uint32_t fg;

    r.y = y;
    hot = g_point_in(&r, g_mx, g_my);
    hunt_add(r);

    ui_round_fill(r, 8, osk_key_fill(k, hot));
    fg = hot ? 0xFFFFFF : C_TEXT;

    while (k->label[n]) n++;
    ui_text_transparent(r.x + (r.w - n * 16) / 2, r.y + (r.h - 32) / 2,
                        k->label, fg);
}

static void osk_activate(const struct OskKey *k) {
    if (k->kind == OK_SHIFT) {
        g_osk_page = (g_osk_page == 0) ? 1 : 0;
        return;
    }
    if (k->kind == OK_PAGE) {
        g_osk_page = (g_osk_page == 2) ? 0 : 2;
        return;
    }

    switch (k->kind) {
    case OK_CHAR:   gui_key_inject(k->code); break;
    case OK_BACK:   gui_key_inject('\b'); break;
    case OK_ENTER:  gui_key_inject('\r'); break;
    case OK_SPACE:  gui_key_inject(' '); break;
    case OK_LEFT:   gui_key_inject((char)0xF1); break;
    case OK_RIGHT:  gui_key_inject((char)0xF2); break;
    case OK_UP:     gui_key_inject((char)0xF6); break;
    case OK_DOWN:   gui_key_inject((char)0xF7); break;
    default: break;
    }
}

void gui_osk_set_visible(int on) {
    g_osk_open = on ? 1 : 0;
}

int gui_osk_visible(void) {
    return g_osk_open;
}

void gui_osk_render(void) {
    ui_rect handle = gui_osk_handle_rect();
    int hot = g_point_in(&handle, g_mx, g_my);

    if (g_osk_open) {
        ui_rect panel = gui_osk_panel_rect();
        const struct OskRow *rows = osk_rows();

        ui_shadow(panel, 18, 16);
        ui_round_panel(panel, 16, C_BORDER, C_PANEL);

        for (int i = 0; i < OSK_ROWS; i++) {
            int x_cursor = panel.x + OSK_PAD;
            int y = panel.y + OSK_PAD + i * (OSK_KEY_H + OSK_GAP);

            for (int j = 0; j < rows[i].count; j++) {
                osk_draw_key(&panel, &rows[i], j, &x_cursor, y);
            }
        }
    }

    /* 把手最后画：展开时它压在面板右缘之上，保证随时可收回。 */
    ui_round_panel(handle, 12, C_BORDER, hot ? C_HOVER : C_PANEL2);
    hunt_add(handle);

    ui_text_transparent(handle.x + 6, handle.y + 4,
                        g_osk_open ? "<" : ">", C_ACCENT);

    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 2; col++) {
            ui_rect dot;
            dot.x = handle.x + 7 + col * 9;
            dot.y = handle.y + 40 + row * 10;
            dot.w = 6;
            dot.h = 5;
            ui_round_fill(dot, 2, C_ACCENT3);
        }
    }
}

int gui_osk_click(int x, int y) {
    ui_rect handle = gui_osk_handle_rect();

    if (g_point_in(&handle, x, y)) {
        g_osk_open = !g_osk_open;
        dirty_all();
        return 1;
    }

    if (!g_osk_open) return 0;

    ui_rect panel = gui_osk_panel_rect();
    if (!g_point_in(&panel, x, y)) return 0;

    const struct OskRow *rows = osk_rows();
    for (int i = 0; i < OSK_ROWS; i++) {
        int x_cursor = panel.x + OSK_PAD;
        int y = panel.y + OSK_PAD + i * (OSK_KEY_H + OSK_GAP);

        for (int j = 0; j < rows[i].count; j++) {
            ui_rect r = osk_key_rect(&panel, &rows[i], j, &x_cursor);
            r.y = y;

            if (g_point_in(&r, x, y)) {
                osk_activate(&rows[i].keys[j]);
                /* 面板本身（Shift/翻页/悬停）需要重绘；
                 * 注入的字符由主循环的键盘路径标脏。 */
                dirty_add_rect(&panel);
                return 1;
            }
        }
    }

    /* 点在面板空白处：吃掉，避免误触底层窗口。 */
    return 1;
}

#else  /* !SAYLTER_MINI */

#include "gui_osk.h"

ui_rect gui_osk_handle_rect(void) {
    ui_rect r = { 0, 0, 0, 0 };
    return r;
}

ui_rect gui_osk_panel_rect(void) {
    ui_rect r = { 0, 0, 0, 0 };
    return r;
}

void gui_osk_render(void) {}

int gui_osk_click(int x, int y) {
    (void)x;
    (void)y;
    return 0;
}

int gui_osk_visible(void) {
    return 0;
}

void gui_osk_set_visible(int on) {
    (void)on;
}

#endif /* SAYLTER_MINI */
