/* ============================================================
 * gui_notify.c - 通知浮层与通知中心
 * ------------------------------------------------------------
 * 位置固定在右下角（不搬右上角），行为学 macOS：
 *   - 滑入 / 停留 / 滑出，悬停暂停倒计时；
 *   - 同一应用折叠成一组，只完整显示最新一条，下面露堆叠边，
 *     右上角计数角标；点角标或组头展开该应用的全部条目；
 *   - 不同应用按时间排队，最多同时 3 组，超出的一组收起进历史；
 *   - 点正文打开通知中心并高亮，点按钮走 delivery 语义。
 *
 * 为什么单独一个文件而不是塞进 gui_dialog.c：
 *   gui_dialog.c 里那个 gui_toast 是"内核自己的单行状态提示"
 *   （保存成功之类），生命周期由内核代码控制；通知是"应用发来的
 *   对象"，有自己的队列、折叠、持久化与按钮。两者只是长得像，
 *   混在一起会让"通知要不要落盘"变成一个问题。
 *
 * 截图排除：
 *   通知是临时浮层，不属于桌面内容。截图前由 dlg_capture 调
 *   gui_notify_set_suppressed(1)，重绘一帧"通知不存在"的桌面再拷贝，
 *   而不是事后把通知像素涂掉——涂掉会连下面的窗口一起糊掉。
 * ============================================================ */

#include <stdint.h>

#include "gui_internal.h"
#include "notification.h"
#include "net.h"
#include "ui.h"

/* ============================================================
 * 布局常量
 * ------------------------------------------------------------
 * 卡片宽度跟随屏幕：1600x900 上用 380，1024x768 上 380 会占掉近
 * 四成宽度，所以按屏宽夹在 300..380 之间。高度由内容算，不写死。
 * ============================================================ */

#define NF_W_MIN          300
#define NF_W_MAX          380
#define NF_MARGIN         18
#define NF_RADIUS         12
#define NF_PAD            14

/* 行高与按钮高度全部从渲染器的度量来，不再自己写 22 / 30。
 * 第一版把正文行距写成 22，而字形本身就 32 高，标题和正文必然
 * 叠在一起——这是"数字不该由调用方猜"的直接证据。 */
#define NF_LINE_H         (UI_CELL_H + UI_LINE_GAP)   /* 42 */
#define NF_HEAD_H         UI_CELL_H                   /* 32 */
#define NF_BTN_H          36
#define NF_BTN_GAP        8
#define NF_BODY_LINES     2

#define NF_STACK_STEP     7
#define NF_STACK_MAX      2
#define NF_SLIDE_MS       180
#define NF_FADE_MS        220
#define NF_HOLD_MS        6000

#define NF_CENTER_W       380
#define NF_CENTER_MAX_H   560
/* 通知中心一条记录：标题一行 + 正文一行 + 上下内边距。
 * 组头（应用名 + 清除按钮）在渲染时单独占一行。 */
#define NF_ROW_H          (UI_CELL_H * 2 + 20)

/* 清除按钮的高度跟字高走；宽度在渲染时用 ui_pill_w() 按文字实测，
 * 不再写死 140——四个汉字 128px 加内边距就顶出面板了。 */
#define NF_CLEAR_BTN_H    (UI_CELL_H + 8)
#define NF_APP_CLEAR_H    (UI_CELL_H + 4)

/* ============================================================
 * 状态
 * ============================================================ */

struct NotifyGroupState {
    int      used;
    char     app[SAYLTER_NOTIFY_APP_MAX];
    uint32_t newest_id;
    uint32_t expire_ms;
    uint32_t born_ms;
    int      expanded;
    int      scroll;          /* 展开态滚动偏移（条目数） */
};

static struct NotifyGroupState g_ng[NOTIFY_MAX_GROUPS];

static int      g_suppressed = 0;
static int      g_center_open = 0;
static uint32_t g_center_born_ms = 0;
static int      g_bell_hover = 0;
static int      g_hover_group = -1;
static int      g_hover_item = -1;
static int      g_hover_btn = -1;
static int      g_hover_close = -1;
static int      g_center_hover_row = -1;
static int      g_center_scroll = 0;

/* 上一帧画过的包围盒：失效时按它标脏，避免"通知消失了但屏幕
 * 上还留着半张卡片"。 */
static ui_rect  g_box;
static int      g_box_valid = 0;

/* 通知中心里被点开的条目（高亮用）。 */
static uint32_t g_highlight_id = 0;

/* ============================================================
 * 小工具
 * ============================================================ */

static int nf_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void nf_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int nf_streq(const char *a, const char *b) {
    int i = 0;
    if (!a || !b) return a == b;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static int nf_card_w(void) {
    int w = gW / 4;
    if (w < NF_W_MIN) w = NF_W_MIN;
    if (w > NF_W_MAX) w = NF_W_MAX;
    if (w > gW - 40) w = gW - 40;
    return w;
}

/* 把"开机毫秒"换算成 HH:MM。记录里同时存了墙上秒，但界面上
 * 只需要相对时间，用墙上秒更稳（重启后仍然对）。 */
static void nf_time_text(const struct NotifyRecord *r, char out[6]) {
    uint32_t secs = r->wall_sec;
    if (!secs) {
        /* 没有墙上时间时退化成"开机多久"，至少不是一片空白。 */
        uint32_t m = r->created_ms / 60000u;
        out[0] = (char)('0' + (m / 600) % 10);
        out[1] = (char)('0' + (m / 60) % 10);
        out[2] = ':';
        out[3] = (char)('0' + (m % 60) / 10);
        out[4] = (char)('0' + (m % 60) % 10);
        out[5] = '\0';
        return;
    }
    uint32_t tod = secs % 86400u;
    uint32_t h = tod / 3600u;
    uint32_t mi = (tod % 3600u) / 60u;
    out[0] = (char)('0' + (h / 10) % 10);
    out[1] = (char)('0' + h % 10);
    out[2] = ':';
    out[3] = (char)('0' + (mi / 10) % 10);
    out[4] = (char)('0' + mi % 10);
    out[5] = '\0';
}

static void nf_count_text(int n, char *out, int cap) {
    int p = 0;
    if (n >= 100 && p < cap - 1) out[p++] = (char)('0' + (n / 100) % 10);
    if (n >= 10 && p < cap - 1) out[p++] = (char)('0' + (n / 10) % 10);
    if (p < cap - 1) out[p++] = (char)('0' + n % 10);
    out[p] = '\0';
}

/* 卡片高度：上内边距 + 头部行 + 标题行 + 正文行 + 可选按钮行 + 下内边距。
 * 每一行的增量都是 NF_LINE_H（字形 + 行距），不再出现"行距比字还小"
 * 这种账。正文行数按实测宽度决定，不是无条件占两行。 */
static int nf_body_lines(const struct NotifyRecord *r, int inner_w) {
    if (!r->body[0]) return 0;
    int w = ui_text_width(r->body);
    if (w <= inner_w) return 1;
    if (w <= inner_w * 2) return 2;
    return NF_BODY_LINES;
}

static int nf_card_h(const struct NotifyRecord *r) {
    int inner_w = nf_card_w() - NF_PAD * 2;
    int h = NF_PAD * 2 + NF_HEAD_H + NF_LINE_H;      /* 头部 + 标题 */
    h += nf_body_lines(r, inner_w) * NF_LINE_H;
    if (r->button_count > 0) h += NF_BTN_GAP + NF_BTN_H;
    return h;
}

/* ============================================================
 * 组维护
 * ============================================================ */

static int nf_find_group(const char *app) {
    for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
        if (g_ng[i].used && nf_streq(g_ng[i].app, app)) return i;
    }
    return -1;
}

/* 找一个空组；没有空组时挤掉最旧的一组（它已经显示够了，
 * 历史还在通知中心里，用户不会真的丢掉任何东西）。 */
static int nf_alloc_group(void) {
    for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
        if (!g_ng[i].used) return i;
    }
    int oldest = 0;
    for (int i = 1; i < NOTIFY_MAX_GROUPS; i++) {
        if ((int32_t)(g_ng[i].born_ms - g_ng[oldest].born_ms) < 0) oldest = i;
    }
    g_ng[oldest].used = 0;
    return oldest;
}

/* 组内条目数上限：展开态最多画 5 条，多出来的显示"还有 X 条"。
 * 不做无上限滚动，因为右下角浮层不是通知中心，用户真想翻历史
 * 应该点开通知中心。 */
#define NF_EXPAND_MAX 5

static int nf_group_items(int gi) {
    if (gi < 0 || gi >= NOTIFY_MAX_GROUPS) return 0;
    return notification_app_count(g_ng[gi].app);
}

/* 取组内第 nth 条（0 = 最新）。 */
static const struct NotifyRecord *nf_group_at(int gi, int nth) {
    if (gi < 0 || gi >= NOTIFY_MAX_GROUPS) return 0;
    return notification_app_at(g_ng[gi].app, nth + g_ng[gi].scroll);
}

/* ============================================================
 * 外观
 * ============================================================ */

static void nf_union(ui_rect *acc, int *valid, ui_rect r) {
    if (r.w <= 0 || r.h <= 0) return;
    if (!*valid) {
        *acc = r;
        *valid = 1;
        return;
    }
    int x0 = acc->x < r.x ? acc->x : r.x;
    int y0 = acc->y < r.y ? acc->y : r.y;
    int x1 = (acc->x + acc->w) > (r.x + r.w) ? (acc->x + acc->w) : (r.x + r.w);
    int y1 = (acc->y + acc->h) > (r.y + r.h) ? (acc->y + acc->h) : (r.y + r.h);
    acc->x = x0;
    acc->y = y0;
    acc->w = x1 - x0;
    acc->h = y1 - y0;
}

void gui_notify_invalidate(void) {
    if (g_box_valid) {
        dirty_add(g_box.x - NF_MARGIN, g_box.y - NF_MARGIN,
                  g_box.w + NF_MARGIN * 2, g_box.h + NF_MARGIN * 2);
        g_box_valid = 0;
    }
    /* 铃铛的未读角标也要跟着刷新。 */
    ui_rect b = gui_notify_bell_rect();
    dirty_add(b.x - 6, b.y - 6, b.w + 12, b.h + 12);

    if (g_center_open) {
        ui_rect c = gui_notify_center_rect();
        dirty_add(c.x - 20, c.y - 20, c.w + 40, c.h + 40);
    }
}

void gui_notify_set_suppressed(int on) {
    g_suppressed = on ? 1 : 0;
}

int gui_notify_suppressed(void) {
    return g_suppressed;
}

/* ============================================================
 * 铃铛（任务栏）
 * ------------------------------------------------------------
 * 铃铛是任务栏的一部分，不是浮层。位置按任务栏方向算：
 * 横向任务栏在网络图标左边，竖向任务栏在网络图标上方。
 * ============================================================ */

ui_rect gui_notify_bell_rect(void) {
    if (gui_tb_pos() == GUI_TB_LEFT) {
        return (ui_rect){ 16, gH - 264, 56, 48 };
    }
    if (gui_tb_pos() == GUI_TB_RIGHT) {
        return (ui_rect){ gW - 72, gH - 264, 56, 48 };
    }
    return (ui_rect){ gW - 268, gui_taskbar_bar_y() + 8, 40, 40 };}

/* 手绘铃铛：一个钟形轮廓 + 底部小锤。用矩形与圆角拼，不依赖
 * 任何图标字体——图标字体缺字时的表现是"按钮位置一片空白"，
 * 用户根本不知道那里有个入口。 */
void gui_notify_bell_draw(ui_rect r, int unread) {
    uint32_t fg = g_bell_hover ? C_TEXT : C_DIM;
    int cx = r.x + r.w / 2;
    int cy = r.y + r.h / 2;

    /* 钟罩：上窄下宽的梯形，用三行圆角矩形近似。 */
    int bell_w = 16;
    ui_round_fill((ui_rect){ cx - 3, cy - 9, 6, 4 }, 2, fg);
    ui_round_fill((ui_rect){ cx - 6, cy - 6, 12, 9 }, 3, fg);
    ui_round_fill((ui_rect){ cx - bell_w / 2, cy + 2, bell_w, 4 }, 2, fg);
    /* 钟锤 */
    ui_round_fill((ui_rect){ cx - 2, cy + 7, 4, 3 }, 2, fg);

    if (unread > 0) {
        /* 未读角标：右上角红点，带数字。数字超过 99 显示 99+，
         * 这里最多两位，够用且不会把角标撑成一条。 */
        char txt[4];
        if (unread > 99) {
            txt[0] = '9'; txt[1] = '9'; txt[2] = '+'; txt[3] = '\0';
        } else {
            txt[0] = (char)('0' + (unread / 10) % 10);
            txt[1] = (unread % 10) ? (char)('0' + unread % 10) : '\0';
            if (txt[0] == '0') { txt[0] = txt[1]; txt[1] = '\0'; }
            txt[2] = '\0';
        }
        int bw = unread > 9 ? 22 : 16;
        ui_round_fill((ui_rect){ r.x + r.w - bw - 2, r.y + 2, bw, 16 }, 8, C_ERR);
        ui_text_transparent(r.x + r.w - bw + (unread > 9 ? 2 : 4), r.y + 4,
                            txt, 0xFFFFFF);
    }
}

/* ============================================================
 * 通知卡片
 * ============================================================ */

/* 画一条通知的完整内容。返回画出来的高度。
 * ox/oy 是卡片左上角，正文与按钮都按它排版。
 *
 * 排版规则（与 nf_card_h 必须严格一致，否则会出现"看得见点不到"）：
 *   上内边距 → 头部行(应用名 + 右对齐时间) → 标题行 → 正文 N 行
 *   → 可选按钮行 → 下内边距
 * 每个纵向增量都来自 NF_LINE_H / NF_HEAD_H，没有一处手写的 22。 */
static int nf_card_body(int gi, const struct NotifyRecord *r,
                        int ox, int oy, int w, int full) {
    int inner_w = w - NF_PAD * 2;
    int y = oy + NF_PAD;

    /* 头部行：应用名左，时间右。时间用 ui_text_right 贴着右内边距，
     * 不再"在右边留 40px"——"18:42" 本身就要 80px。 */
    char t[6];
    nf_time_text(r, t);
    int time_w = ui_text_width(t);
    int name_w = inner_w - time_w - 12;
    if (name_w < UI_CELL_W * 4) name_w = UI_CELL_W * 4;
    gui_text_n(ox + NF_PAD, y, r->app, name_w / UI_CELL_W, C_ACCENT);
    ui_text_right(ox + w - NF_PAD, y, t, C_DIM);
    y += NF_HEAD_H;

    /* 标题行：无论有没有标题都占一行高度。
     * 不占的话"只有正文"的通知会顶着卡片上沿，和有标题的两条
     * 摞在一起时高度不一致，列表看起来像漏排了一行。 */
    if (r->title[0]) {
        gui_text_n(ox + NF_PAD, y, r->title, inner_w / UI_CELL_W, C_TEXT);
    }
    y += NF_LINE_H;

    /* 正文：按实测像素宽度决定占 1 行还是 2 行，不做无条件两行。 */
    if (full && r->body[0]) {
        int lines = nf_body_lines(r, inner_w);
        gui_text_n(ox + NF_PAD, y, r->body,
                   (inner_w * lines) / UI_CELL_W, C_TEXT);
        y += lines * NF_LINE_H;
    }

    /* 按钮行：等分可用宽度、文字居中。等分而不是按各自文字宽度
     * 依次排，是因为长短不齐的按钮会参差得像没对齐；等分之后
     * 超长的那个用 gui_text_n 截断，不会顶出面板。 */
    if (r->button_count > 0) {
        int n = (int)r->button_count;
        int total_gap = (n - 1) * NF_BTN_GAP;
        int bw = (inner_w - total_gap) / n;
        if (bw < UI_CELL_W * 3) bw = UI_CELL_W * 3;
        int by = y + NF_BTN_GAP;
        int ty = by + (NF_BTN_H - UI_CELL_H) / 2;

        for (int b = 0; b < n; b++) {
            int bx = ox + NF_PAD + b * (bw + NF_BTN_GAP);
            ui_rect br = { bx, by, bw, NF_BTN_H };
            int hot = (full && g_hover_group == gi && g_hover_btn == b);
            ui_round_fill(br, 6, hot ? C_ACCENT : C_PANEL3);

            uint32_t fg = hot ? 0xFFFFFF : C_TEXT;
            int tw = ui_text_width(r->button_text[b]);
            if (tw <= bw - 16) {
                ui_text_center(bx + bw / 2, ty, r->button_text[b], fg);
            } else {
                gui_text_n(bx + 8, ty, r->button_text[b],
                           (bw - 16) / UI_CELL_W, fg);
            }
        }
        y = by + NF_BTN_H;
    }

    return y + NF_PAD - oy;
}

/* 画一组折叠态：最新一条 + 堆叠边 + 角标。 */
static int nf_draw_collapsed(int gi, int x, int y_bottom, int w,
                             ui_rect *acc, int *acc_valid) {
    const struct NotifyRecord *r = nf_group_at(gi, 0);
    if (!r) return y_bottom;

    int count = nf_group_items(gi);
    int layers = count - 1;
    if (layers > NF_STACK_MAX) layers = NF_STACK_MAX;

    int h = nf_card_h(r);
    int y = y_bottom - h;

    /* 堆叠边：先画最下面那层，再逐层往上，最后画卡片本身。
     * 每条比卡片窄 12px 并居中，露出的"边"才有层次感。 */
    for (int k = layers; k >= 1; k--) {
        int inset = k * 6;
        ui_rect edge = { x + inset, y + h - 6 + (k - 1) * NF_STACK_STEP - 2,
                         w - inset * 2, 14 };
        ui_round_fill(edge, 8, C_PANEL2);
    }

    ui_rect card = { x, y, w, h };
    ui_shadow(card, NF_RADIUS, 10);
    ui_round_panel_glass(card, NF_RADIUS, C_BORDER, C_TIP_BG, 224);
    nf_card_body(gi, r, x, y, w, 1);

    nf_union(acc, acc_valid, card);
    if (layers > 0) {
        ui_rect edges = { x, y + h - 8, w, layers * NF_STACK_STEP + 14 };
        nf_union(acc, acc_valid, edges);
    }

    /* 角标：右上角，只在有折叠时出现。点它是展开。
     * 高度必须容得下字形（32px），第一版做成 20 高，数字上下各被裁掉
     * 一截，看起来像"角标上有个洞"。 */
    if (count > 1) {
        char txt[4];
        nf_count_text(count, txt, (int)sizeof(txt));
        int bw = count > 9 ? UI_CELL_W * 2 + 8 : UI_CELL_W + 12;
        ui_rect badge = { x + w - bw - 10, y - 8, bw, NF_CLEAR_BTN_H };
        ui_round_fill(badge, NF_CLEAR_BTN_H / 2, C_ACCENT);
        ui_text_center(badge.x + bw / 2,
                       badge.y + (NF_CLEAR_BTN_H - UI_CELL_H) / 2,
                       txt, 0xFFFFFF);
        nf_union(acc, acc_valid, badge);
    }

    /* 关闭按钮：悬停时才画，避免卡片上堆满控件。 */
    if (g_hover_group == gi) {
        ui_rect cb = { x + w - 34, y + 6, UI_CELL_W + 8, UI_CELL_W + 8 };
        ui_round_fill(cb, 6, g_hover_close == gi ? C_ERR : C_PANEL3);
        ui_text_center(cb.x + cb.w / 2, cb.y + (cb.h - UI_CELL_H) / 2,
                       "x", C_TEXT);
        nf_union(acc, acc_valid, cb);
    }

    return y;
}

/* 画一组展开态：纵向列出该应用的全部条目（最多 5 条）。 */
static int nf_draw_expanded(int gi, int x, int y_bottom, int w,
                            ui_rect *acc, int *acc_valid) {
    int total = nf_group_items(gi);
    if (total <= 0) return y_bottom;

    int shown = total - g_ng[gi].scroll;
    if (shown > NF_EXPAND_MAX) shown = NF_EXPAND_MAX;
    if (shown <= 0) {
        g_ng[gi].scroll = 0;
        shown = total > NF_EXPAND_MAX ? NF_EXPAND_MAX : total;
    }

    /* 先算总高，再自底向上画。 */
    int heights[NF_EXPAND_MAX];
    int total_h = 0;
    for (int i = 0; i < shown; i++) {
        const struct NotifyRecord *r = nf_group_at(gi, i);
        heights[i] = r ? nf_card_h(r) : 0;
        if (heights[i] > 0) total_h += heights[i] + 6;
    }
    if (total_h <= 0) return y_bottom;

    int y = y_bottom - total_h;
    int top = y;

    for (int i = 0; i < shown; i++) {
        const struct NotifyRecord *r = nf_group_at(gi, i);
        if (!r) continue;
        int h = heights[i];
        ui_rect card = { x, y, w, h };
        int hot = (g_hover_group == gi && g_hover_item == i);
        ui_shadow(card, NF_RADIUS, 8);
        if (hot) {
            ui_round_panel(card, NF_RADIUS, C_ACCENT, C_PANEL);
        } else {
            ui_round_panel_glass(card, NF_RADIUS, C_BORDER, C_TIP_BG, 224);
        }
        nf_card_body(gi, r, x, y, w, 1);
        nf_union(acc, acc_valid, card);
        y += h + 6;
    }

    /* 收起提示 + 溢出计数 */
    int rest = total - shown - g_ng[gi].scroll;
    if (rest > 0) {
        /* 中文是多字节序列，不能用 char 常量去拼（'条' 会被编译器
         * 截成单字节并报 multichar）。分开画三段，顺便让每段都能
         * 用 ui_text_width 精确排版。 */
        char num[8];
        nf_count_text(rest, num, (int)sizeof(num));
        int nx = x + 12;
        ui_text_transparent(nx, y + 2, "还有", C_DIM);
        nx += ui_text_width("还有") + 6;
        ui_text_transparent(nx, y + 2, num, C_DIM);
        nx += ui_text_width(num) + 6;
        ui_text_transparent(nx, y + 2, "条", C_DIM);
        y += NF_LINE_H;
    }

    /* "点击收起"提示：占一行高度，别再写死 22——
     * 那正是标题与正文重叠的同一个错误。 */
    ui_rect head = { x, top - NF_LINE_H, w, NF_LINE_H };
    ui_text_transparent(x + 12, top - NF_LINE_H + (NF_LINE_H - UI_CELL_H) / 2,
                        "点击收起", C_DIM);
    nf_union(acc, acc_valid, head);

    return top;
}

/* ============================================================
 * 通知中心
 * ============================================================ */

ui_rect gui_notify_center_rect(void) {
    int w = NF_CENTER_W;
    if (w > gW - 40) w = gW - 40;
    int h = gH - 120;
    if (h > NF_CENTER_MAX_H) h = NF_CENTER_MAX_H;
    if (h < 260) h = 260;

    int x = gW - w - 16;
    int y = (gH - h) / 2;
    if (gui_tb_pos() == GUI_TB_TOP) y += GUI_TASKBAR_H / 2;
    if (y < 16) y = 16;
    return (ui_rect){ x, y, w, h };
}

int gui_notify_center_open(void) {
    return g_center_open;
}

void gui_notify_open_center(void) {
    if (!g_center_open) {
        g_center_open = 1;
        g_center_born_ms = net_now_ms();
        g_center_scroll = 0;
        /* 打开即全部已读：用户已经"看见"列表了。这是通知中心的
         * 基本语义，不这么做铃铛红点会一直挂着。 */
        notification_mark_all_read();
        gui_notify_invalidate();
    }
}

void gui_notify_close_center(void) {
    if (g_center_open) {
        g_center_open = 0;
        g_center_scroll = 0;
        gui_notify_invalidate();
    }
}

/* 画通知中心：按应用分组的历史列表。
 *
 * 排版全部走渲染器度量（UI_CELL_H / ui_pill_w / ui_text_center /
 * ui_text_right），没有一处"大概是这个数"：
 *   标题行与右侧"全部清除"同一基线；分隔线在标题下方留 12px；
 *   组头与条目之间留 6px；条目内标题与正文相差 UI_CELL_H（32px），
 *   所以不会再叠在一起。 */
static void nf_draw_center(ui_rect *acc, int *acc_valid) {
    ui_rect panel = gui_notify_center_rect();
    ui_shadow(panel, 16, 22);
    ui_round_panel_glass(panel, 16, C_BORDER, C_TIP_BG, 236);
    nf_union(acc, acc_valid, panel);

    const int pad = 20;
    int head_y = panel.y + pad;
    int rule_y = head_y + UI_CELL_H + 12;

    ui_text_transparent(panel.x + pad, head_y, "通知", C_TEXT);

    /* 全部清除：宽度按文字实测，文字在按钮内居中。 */
    int clear_w = ui_pill_w("全部清除");
    ui_rect clear_btn = { panel.x + panel.w - pad - clear_w,
                          head_y - 4, clear_w, NF_CLEAR_BTN_H };
    ui_round_fill(clear_btn, 6,
                  g_center_hover_row == -100 ? C_ERR : C_PANEL3);
    ui_text_center(clear_btn.x + clear_btn.w / 2,
                   clear_btn.y + (NF_CLEAR_BTN_H - UI_CELL_H) / 2,
                   "全部清除", C_TEXT);
    nf_union(acc, acc_valid, clear_btn);

    ui_hline(panel.x + pad, rule_y, panel.w - pad * 2, C_BORDER);

    int total = notification_count();
    if (total <= 0) {
        ui_text_transparent(panel.x + pad, rule_y + 16, "没有通知", C_DIM);
        return;
    }

    /* 列表：索引 0 是最新，按应用分组展示。为了不做复杂的树形布局，
     * 这里按"应用第一次出现"的顺序分组，并在每组第一行画应用名。 */
    int y = rule_y + 16;
    int bottom = panel.y + panel.h - 16;
    int inner_w = panel.w - pad * 2;

    char shown_apps[NOTIFY_MAX_GROUPS * 4][SAYLTER_NOTIFY_APP_MAX];
    int shown_n = 0;

    /* 滚动偏移：列表按"最新在前"排，滚轮增加时从更旧的条目开始画。
     * 渲染与命中检测必须用同一个起点，否则会出现"点到的和看到的
     * 不是同一条"。 */
    int start = g_center_scroll;
    if (start >= total) start = total - 1;
    if (start < 0) start = 0;

    for (int i = start; i < total && y < bottom; i++) {
        const struct NotifyRecord *r = notification_at(total - 1 - i);
        if (!r) continue;

        /* 这个应用已经画过组头了吗 */
        int seen = 0;
        for (int k = 0; k < shown_n; k++) {
            if (nf_streq(shown_apps[k], r->app)) { seen = 1; break; }
        }

        if (!seen && shown_n < (int)(sizeof(shown_apps) / sizeof(shown_apps[0]))) {
            nf_copy(shown_apps[shown_n], r->app, SAYLTER_NOTIFY_APP_MAX);
            shown_n++;

            if (y + UI_CELL_H > bottom) break;
            ui_text_transparent(panel.x + pad, y, r->app, C_ACCENT);

            /* 按应用清除 */
            int aw = ui_pill_w("清除");
            ui_rect app_clear = { panel.x + panel.w - pad - aw,
                                  y - 2, aw, NF_APP_CLEAR_H };
            ui_text_center(app_clear.x + aw / 2, y, "清除", C_DIM);
            nf_union(acc, acc_valid, app_clear);

            y += UI_CELL_H + 6;
        }

        int row_h = NF_ROW_H;
        if (y + row_h > bottom) break;

        ui_rect row = { panel.x + pad, y, inner_w, row_h - 8 };
        int hot = (g_center_hover_row == i);
        if (hot) ui_round_fill(row, 8, C_SEL);
        nf_union(acc, acc_valid, row);

        /* 删除按钮固定在行尾，时间是它的左邻居——
         * 先定这两块，文字宽度才是"剩下的那块"，永远不会撞。 */
        ui_rect del = { row.x + row.w - 26, row.y + row.h / 2 - 11, 22, 22 };
        int time_right = del.x - 12;

        char t[6];
        nf_time_text(r, t);
        int time_w = ui_text_width(t);
        ui_text_right(time_right, row.y + 10, t, C_DIM);

        /* 未读小圆点 */
        int tx = row.x + 14;
        if (!r->read) {
            ui_round_fill((ui_rect){ row.x + 4, row.y + 10 + UI_CELL_H / 2 - 3,
                                     6, 6 }, 3, C_ACCENT);
        }

        int tw = time_right - time_w - 12 - tx;
        if (tw < UI_CELL_W * 4) tw = UI_CELL_W * 4;

        if (r->title[0]) {
            gui_text_n(tx, row.y + 10, r->title, tw / UI_CELL_W, C_TEXT);
        }
        if (r->body[0]) {
            /* 与标题相差一个字形高度：这是"标题和正文重叠"的根因修复。 */
            gui_text_n(tx, row.y + 10 + UI_CELL_H, r->body,
                       tw / UI_CELL_W, C_DIM);
        } else if (!r->title[0]) {
            gui_text_n(tx, row.y + 10, "(无内容)", tw / UI_CELL_W, C_DIM);
        }

        if (g_center_hover_row == i) {
            ui_round_fill(del, 6, C_ERR);
            ui_text_center(del.x + del.w / 2, del.y + (del.h - UI_CELL_H) / 2,
                           "x", C_TEXT);
        }
        nf_union(acc, acc_valid, del);

        /* 高亮被点开的那一条 */
        if (r->id == g_highlight_id) {
            ui_round_panel(row, 8, C_ACCENT, C_SEL);
        }

        y += row_h;
    }

    if (y >= bottom && total > 0) {
        ui_text_transparent(panel.x + 20, panel.y + panel.h - 22,
                            "更多通知请清理后再看", C_DIM);
    }
}

/* ============================================================
 * 渲染入口
 * ============================================================ */

void gui_notify_render(void) {
    ui_rect acc;
    int acc_valid = 0;

    if (g_suppressed) {
        /* 截图模式：这一帧什么通知都不画。包围盒照旧记录，
         * 还原时按它标脏。 */
        g_box_valid = 0;
        return;
    }

    if (!g_center_open) {
        /* 自底向上排组：最新的组最靠下（视觉上"刚刚弹出来"）。 */
        int w = nf_card_w();
        int x = gW - w - NF_MARGIN;
        int y_bottom = gH - 70;

        if (gui_tb_pos() == GUI_TB_BOTTOM) y_bottom = gui_work_bottom() - NF_MARGIN;
        else if (gui_tb_pos() == GUI_TB_TOP) y_bottom = gH - NF_MARGIN;
        else y_bottom = gH - NF_MARGIN;

        /* 按 born_ms 从新到旧：编号越小越新，从下往上画。 */
        int order[NOTIFY_MAX_GROUPS];
        int n = 0;
        for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
            if (g_ng[i].used) order[n++] = i;
        }
        for (int i = 0; i < n; i++) {
            for (int k = i + 1; k < n; k++) {
                if ((int32_t)(g_ng[order[k]].born_ms - g_ng[order[i]].born_ms) < 0) {
                    int t = order[i];
                    order[i] = order[k];
                    order[k] = t;
                }
            }
        }

        for (int i = 0; i < n; i++) {
            int gi = order[i];
            /* 滑入动画：整组从下往上推 18px，180ms 到位。 */
            uint32_t age = net_now_ms() - g_ng[gi].born_ms;
            int slide = 0;
            if (age < NF_SLIDE_MS) {
                slide = (int)((NF_SLIDE_MS - age) * 18u / NF_SLIDE_MS);
            }
            int yb = y_bottom + slide;

            if (g_ng[gi].expanded) {
                y_bottom = nf_draw_expanded(gi, x, yb, w, &acc, &acc_valid) - 10;
            } else {
                y_bottom = nf_draw_collapsed(gi, x, yb, w, &acc, &acc_valid) - 10;
            }
            if (y_bottom < 40) break;
        }

        if (acc_valid) {
            g_box = acc;
            g_box_valid = 1;
        }
    } else {
        nf_draw_center(&acc, &acc_valid);
        if (acc_valid) {
            g_box = acc;
            g_box_valid = 1;
        }
    }
}

/* ============================================================
 * 每帧推进
 * ------------------------------------------------------------
 * 组的新陈代谢：
 *   - 历史里已经不存在的通知（被删/过期）→ 组消失；
 *   - 到点且鼠标不在组上 → 组滑出；
 *   - 悬停中不倒数（macOS 行为）。
 * ============================================================ */

void gui_notify_tick(void) {
    uint32_t now = net_now_ms();
    int changed = 0;

    for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
        struct NotifyGroupState *g = &g_ng[i];
        if (!g->used) continue;

        int count = notification_app_count(g->app);
        if (count <= 0) {
            g->used = 0;
            changed = 1;
            continue;
        }

        /* 组里最新一条换了（应用又发了一条），刷新倒计时。 */
        const struct NotifyRecord *r = notification_app_at(g->app, 0);
        if (r && r->id != g->newest_id) {
            g->newest_id = r->id;
            g->expire_ms = now + NF_HOLD_MS;
            g->born_ms = now;
            g->scroll = 0;
            changed = 1;
        }

        if (g_hover_group == i) {
            g->expire_ms = now + NF_HOLD_MS;
            continue;
        }

        if (g->expire_ms && (int32_t)(now - g->expire_ms) >= 0 && !g->expanded) {
            g->used = 0;
            changed = 1;
        }

        /* 滑入动画期间必须持续标脏：桌面只在有脏矩形时 present，
         * 不标脏的话通知会停在"推到一半"的位置不动。 */
        if (g->used && (uint32_t)(now - g->born_ms) < NF_SLIDE_MS) {
            changed = 1;
        }
    }

    if (changed) gui_notify_invalidate();
}

/* 通知子系统有新通知时调这里：把通知并进对应的组。
 * 由 notification_send 之后的 GUI 主循环调用（见 gui.c）。 */
void gui_notify_sync(void) {
    uint32_t now = net_now_ms();
    int total = notification_count();
    int changed = 0;

    /* 最近的通知逐条同步：同应用并组，不同应用开新组。
     * shown 过滤是"一条只弹一次"的关键：组到点消失后，这里的
     * 同步不能因为记录仍未读又把它弹回来。 */
    for (int i = 0; i < total; i++) {
        const struct NotifyRecord *r = notification_at(i);
        if (!r) continue;
        if (r->read) continue;   /* 已读的不用再占浮层位置 */
        if (r->shown) continue;  /* 已经弹过的不要再弹 */

        int gi = nf_find_group(r->app);
        if (gi < 0) {
            gi = nf_alloc_group();
            struct NotifyGroupState *g = &g_ng[gi];
            g->used = 1;
            nf_copy(g->app, r->app, SAYLTER_NOTIFY_APP_MAX);
            g->newest_id = r->id;
            g->born_ms = now;
            g->expire_ms = now + NF_HOLD_MS;
            g->expanded = 0;
            g->scroll = 0;
            changed = 1;
        } else if (g_ng[gi].newest_id != r->id) {
            g_ng[gi].newest_id = r->id;
            g_ng[gi].born_ms = now;
            g_ng[gi].expire_ms = now + NF_HOLD_MS;
            changed = 1;
        }
        notification_mark_shown(r->id);
    }

    if (changed) gui_notify_invalidate();
}

/* ============================================================
 * 交互
 * ============================================================ */

/* 判断点是否落在某组的哪个部件上。返回部件编号，-1 = 没命中。
 * 布局必须与 nf_draw_collapsed/expanded 完全一致，否则会出现
 * "看得见但点不到"。 */
#define NF_HIT_NONE   0
#define NF_HIT_GROUP  1
#define NF_HIT_BADGE  2
#define NF_HIT_CLOSE  3
#define NF_HIT_BTN    4
#define NF_HIT_CENTER 5

static int nf_hit_toast(int x, int y, int *out_gi, int *out_item,
                        int *out_btn) {
    int w = nf_card_w();
    int cx = gW - w - NF_MARGIN;
    int y_bottom = gH - 70;
    if (gui_tb_pos() == GUI_TB_BOTTOM) y_bottom = gui_work_bottom() - NF_MARGIN;
    else if (gui_tb_pos() == GUI_TB_TOP) y_bottom = gH - NF_MARGIN;
    else y_bottom = gH - NF_MARGIN;

    int order[NOTIFY_MAX_GROUPS];
    int n = 0;
    for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
        if (g_ng[i].used) order[n++] = i;
    }
    for (int i = 0; i < n; i++) {
        for (int k = i + 1; k < n; k++) {
            if ((int32_t)(g_ng[order[k]].born_ms - g_ng[order[i]].born_ms) < 0) {
                int t = order[i];
                order[i] = order[k];
                order[k] = t;
            }
        }
    }

    int yb = y_bottom;
    for (int i = 0; i < n; i++) {
        int gi = order[i];
        if (g_ng[gi].expanded) {
            int total = nf_group_items(gi);
            int shown = total - g_ng[gi].scroll;
            if (shown > NF_EXPAND_MAX) shown = NF_EXPAND_MAX;
            if (shown <= 0) shown = total > NF_EXPAND_MAX ? NF_EXPAND_MAX : total;

            int heights[NF_EXPAND_MAX];
            int total_h = 0;
            for (int k = 0; k < shown; k++) {
                const struct NotifyRecord *r = nf_group_at(gi, k);
                heights[k] = r ? nf_card_h(r) : 0;
                if (heights[k] > 0) total_h += heights[k] + 6;
            }
            int top = yb - total_h;
            int yy = top;
            for (int k = 0; k < shown; k++) {
                const struct NotifyRecord *r = nf_group_at(gi, k);
                if (!r) continue;
                int h = heights[k];
                if (x >= cx && x < cx + w && y >= yy && y < yy + h) {
                    *out_gi = gi;
                    *out_item = k;
                    /* 按钮行 */
                    if (r->button_count > 0) {
                        int by = yy + h - NF_PAD - NF_BTN_H;
                        if (y >= by && y < by + NF_BTN_H) {
                            int inner_w = w - NF_PAD * 2;
                            int bn = (int)r->button_count;
                            int bw = (inner_w - (bn - 1) * NF_BTN_GAP) / bn;
                            if (bw < UI_CELL_W * 3) bw = UI_CELL_W * 3;
                            for (int b = 0; b < bn; b++) {
                                int bx = cx + NF_PAD + b * (bw + NF_BTN_GAP);
                                if (x >= bx && x < bx + bw) {
                                    *out_btn = b;
                                    return NF_HIT_BTN;
                                }
                            }
                        }
                    }
                    return NF_HIT_GROUP;
                }
                yy += h + 6;
            }
            yb = top - NF_LINE_H;
        } else {
            const struct NotifyRecord *r = nf_group_at(gi, 0);
            if (!r) continue;
            int h = nf_card_h(r);
            int top = yb - h;
            /* 角标在卡片右上角上方 6px */
            int count = nf_group_items(gi);
            if (count > 1) {
                int bw = count > 9 ? UI_CELL_W * 2 + 8 : UI_CELL_W + 12;
                ui_rect badge = { cx + w - bw - 10, top - 8, bw, NF_CLEAR_BTN_H };
                if (x >= badge.x && x < badge.x + badge.w &&
                    y >= badge.y && y < badge.y + badge.h) {
                    *out_gi = gi;
                    return NF_HIT_BADGE;
                }
            }
            if (x >= cx && x < cx + w && y >= top && y < top + h) {
                *out_gi = gi;
                *out_item = 0;
                /* 关闭按钮：命中区与 nf_draw_collapsed 画的方块一致 */
                ui_rect cbr = { cx + w - 34, top + 6,
                                UI_CELL_W + 8, UI_CELL_W + 8 };
                if (x >= cbr.x && x < cbr.x + cbr.w &&
                    y >= cbr.y && y < cbr.y + cbr.h) {
                    return NF_HIT_CLOSE;
                }
                /* 按钮行 */
                if (r->button_count > 0) {
                    int by = top + h - NF_PAD - NF_BTN_H;
                    if (y >= by && y < by + NF_BTN_H) {
                        int inner_w = w - NF_PAD * 2;
                        int bn = (int)r->button_count;
                        int bw = (inner_w - (bn - 1) * NF_BTN_GAP) / bn;
                        if (bw < UI_CELL_W * 3) bw = UI_CELL_W * 3;
                        for (int b = 0; b < bn; b++) {
                            int bx = cx + NF_PAD + b * (bw + NF_BTN_GAP);
                            if (x >= bx && x < bx + bw) {
                                *out_btn = b;
                                return NF_HIT_BTN;
                            }
                        }
                    }
                }
                return NF_HIT_GROUP;
            }
            yb = top - 10 - (count > 1 ? NF_STACK_MAX * NF_STACK_STEP : 0);
        }
    }
    return NF_HIT_NONE;
}

int gui_notify_click(int x, int y) {
    if (g_suppressed) return 0;

    /* 通知中心优先：它是模态浮层，点外面关闭。 */
    if (g_center_open) {
        ui_rect panel = gui_notify_center_rect();
        if (!(x >= panel.x && x < panel.x + panel.w &&
              y >= panel.y && y < panel.y + panel.h)) {
            gui_notify_close_center();
            return 1;
        }

        /* 全部清除。坐标必须与 nf_draw_center 完全一致：
         * 宽度是 ui_pill_w 实测出来的，写死数字就会"看得见点不到"。 */
        const int cpad = 20;
        int clear_w = ui_pill_w("全部清除");
        ui_rect clear_btn = { panel.x + panel.w - cpad - clear_w,
                              panel.y + cpad - 4, clear_w, NF_CLEAR_BTN_H };
        if (x >= clear_btn.x && x < clear_btn.x + clear_btn.w &&
            y >= clear_btn.y && y < clear_btn.y + clear_btn.h) {
            notification_clear_all();
            gui_notify_close_center();
            return 1;
        }

        /* 列表命中：与渲染同一套排版 */
        int total = notification_count();
        int rule_y = panel.y + cpad + UI_CELL_H + 12;
        int yy = rule_y + 16;
        int bottom = panel.y + panel.h - 16;
        int inner_w = panel.w - cpad * 2;
        char shown_apps[NOTIFY_MAX_GROUPS * 4][SAYLTER_NOTIFY_APP_MAX];
        int shown_n = 0;

        int start = g_center_scroll;
        if (start >= total) start = total - 1;
        if (start < 0) start = 0;

        for (int i = start; i < total && yy < bottom; i++) {
            const struct NotifyRecord *r = notification_at(total - 1 - i);
            if (!r) continue;

            int seen = 0;
            for (int k = 0; k < shown_n; k++) {
                if (nf_streq(shown_apps[k], r->app)) { seen = 1; break; }
            }
            if (!seen && shown_n < (int)(sizeof(shown_apps) / sizeof(shown_apps[0]))) {
                nf_copy(shown_apps[shown_n], r->app, SAYLTER_NOTIFY_APP_MAX);
                shown_n++;
                if (yy + UI_CELL_H > bottom) break;
                /* 按应用清除 */
                int aw = ui_pill_w("清除");
                ui_rect app_clear = { panel.x + panel.w - cpad - aw,
                                      yy - 2, aw, NF_APP_CLEAR_H };
                if (x >= app_clear.x && x < app_clear.x + app_clear.w &&
                    y >= app_clear.y && y < app_clear.y + app_clear.h) {
                    notification_clear_app(r->app);
                    gui_notify_invalidate();
                    return 1;
                }
                yy += UI_CELL_H + 6;
            }

            int row_h = NF_ROW_H;
            if (yy + row_h > bottom) break;
            ui_rect row = { panel.x + cpad, yy, inner_w, row_h - 8 };
            if (x >= row.x && x < row.x + row.w &&
                y >= row.y && y < row.y + row.h) {
                ui_rect del = { row.x + row.w - 26,
                                row.y + row.h / 2 - 11, 22, 22 };
                if (x >= del.x && x < del.x + del.w &&
                    y >= del.y && y < del.y + del.h) {
                    notification_remove(r->id);
                } else {
                    notification_mark_read(r->id);
                    g_highlight_id = r->id;
                }
                gui_notify_invalidate();
                return 1;
            }
            yy += row_h;
        }
        return 1;
    }

    /* 铃铛 */
    ui_rect bell = gui_notify_bell_rect();
    if (x >= bell.x && x < bell.x + bell.w &&
        y >= bell.y && y < bell.y + bell.h) {
        gui_notify_open_center();
        return 1;
    }

    int gi = -1, item = 0, btn = -1;
    int hit = nf_hit_toast(x, y, &gi, &item, &btn);
    if (hit == NF_HIT_NONE) return 0;

    if (hit == NF_HIT_BADGE || hit == NF_HIT_GROUP || hit == NF_HIT_BTN) {
        if (gi < 0) return 1;

        if (hit == NF_HIT_BTN) {
            const struct NotifyRecord *r = g_ng[gi].expanded
                ? nf_group_at(gi, item) : nf_group_at(gi, 0);
            if (!r) return 1;
            int rc = notification_click_button(r->id, (uint32_t)btn);
            if (rc < 0) {
                /* 拉起失败：不静默。界面标红由下一次渲染按记录状态体现，
                 * 这里至少让它立刻重画一次，用户能看到按钮反应。 */
                gui_notify_invalidate();
            }
            gui_notify_invalidate();
            return 1;
        }

        if (hit == NF_HIT_BADGE) {
            g_ng[gi].expanded = 1;
            g_ng[gi].scroll = 0;
            gui_notify_invalidate();
            return 1;
        }

        /* NF_HIT_GROUP：展开态点单条 = 关闭该条；
         * 折叠态点正文 = 打开通知中心并高亮。 */
        if (g_ng[gi].expanded) {
            const struct NotifyRecord *r = nf_group_at(gi, item);
            if (r) notification_remove(r->id);
            if (notification_app_count(g_ng[gi].app) <= 0) g_ng[gi].used = 0;
            gui_notify_invalidate();
            return 1;
        }

        const struct NotifyRecord *r = nf_group_at(gi, 0);
        if (r) {
            g_highlight_id = r->id;
            notification_mark_read(r->id);
        }
        gui_notify_open_center();
        return 1;
    }

    if (hit == NF_HIT_CLOSE) {
        if (gi >= 0) {
            /* 整组关闭 = 该应用全部清除。 */
            notification_clear_app(g_ng[gi].app);
            g_ng[gi].used = 0;
            gui_notify_invalidate();
        }
        return 1;
    }

    return 1;
}

/* 悬停：只更新状态并标脏，不消费点击。 */
void gui_notify_hover(int x, int y) {
    int new_bell = 0;
    ui_rect bell = gui_notify_bell_rect();
    if (x >= bell.x && x < bell.x + bell.w &&
        y >= bell.y && y < bell.y + bell.h) {
        new_bell = 1;
    }
    if (new_bell != g_bell_hover) {
        g_bell_hover = new_bell;
        gui_notify_invalidate();
    }

    int gi = -1, item = 0, btn = -1;
    int hit = nf_hit_toast(x, y, &gi, &item, &btn);
    int new_group = (hit == NF_HIT_NONE) ? -1 : gi;
    int new_item = (hit == NF_HIT_BTN || hit == NF_HIT_GROUP) ? item : -1;
    int new_btn = (hit == NF_HIT_BTN) ? btn : -1;
    int new_close = (hit == NF_HIT_CLOSE) ? gi : -1;

    if (new_group != g_hover_group || new_item != g_hover_item ||
        new_btn != g_hover_btn || new_close != g_hover_close) {
        g_hover_group = new_group;
        g_hover_item = new_item;
        g_hover_btn = new_btn;
        g_hover_close = new_close;
        gui_notify_invalidate();
    }

    if (g_center_open) {
        ui_rect panel = gui_notify_center_rect();
        int row_hover = -1;
        if (x >= panel.x && x < panel.x + panel.w &&
            y >= panel.y && y < panel.y + panel.h) {
            const int hpad = 20;
            int clear_w = ui_pill_w("全部清除");
            ui_rect clear_btn = { panel.x + panel.w - hpad - clear_w,
                                  panel.y + hpad - 4, clear_w,
                                  NF_CLEAR_BTN_H };
            if (x >= clear_btn.x && x < clear_btn.x + clear_btn.w &&
                y >= clear_btn.y && y < clear_btn.y + clear_btn.h) {
                row_hover = -100;
            } else {
                int total = notification_count();
                int yy = panel.y + hpad + UI_CELL_H + 12 + 16;
                int bottom = panel.y + panel.h - 16;
                char seen_apps[NOTIFY_MAX_GROUPS * 4][SAYLTER_NOTIFY_APP_MAX];
                int seen_n = 0;
                int start = g_center_scroll;
                if (start >= total) start = total - 1;
                if (start < 0) start = 0;
                for (int i = start; i < total && yy < bottom; i++) {
                    const struct NotifyRecord *r = notification_at(total - 1 - i);
                    if (!r) continue;
                    int seen = 0;
                    for (int k = 0; k < seen_n; k++) {
                        if (nf_streq(seen_apps[k], r->app)) { seen = 1; break; }
                    }
                    if (!seen && seen_n < (int)(sizeof(seen_apps) / sizeof(seen_apps[0]))) {
                        nf_copy(seen_apps[seen_n], r->app, SAYLTER_NOTIFY_APP_MAX);
                        seen_n++;
                        if (yy + UI_CELL_H > bottom) break;
                        yy += UI_CELL_H + 6;
                    }
                    int row_h = NF_ROW_H;
                    if (yy + row_h > bottom) break;
                    ui_rect row = { panel.x + hpad, yy,
                                    panel.w - hpad * 2, row_h - 8 };
                    if (x >= row.x && x < row.x + row.w &&
                        y >= row.y && y < row.y + row.h) {
                        row_hover = i;
                        break;
                    }
                    yy += row_h;
                }
            }
        }
        if (row_hover != g_center_hover_row) {
            g_center_hover_row = row_hover;
            gui_notify_invalidate();
        }
    }
}

/* Esc 关闭通知中心。返回 1 = 已消费该按键。 */
int gui_notify_key(char key) {
    if (key == 27 && g_center_open) {
        gui_notify_close_center();
        return 1;
    }
    return 0;
}

/* 滚轮：展开态的组滚动条目，通知中心滚动列表。 */
int gui_notify_wheel(int delta) {
    if (g_center_open) {
        /* 通知中心一次性画完能画的条目，滚动只影响起始偏移。 */
        g_center_scroll -= delta;
        if (g_center_scroll < 0) g_center_scroll = 0;
        gui_notify_invalidate();
        return 1;
    }

    if (g_hover_group < 0) return 0;
    if (!g_ng[g_hover_group].expanded) return 0;

    int total = nf_group_items(g_hover_group);
    int max_scroll = total - NF_EXPAND_MAX;
    if (max_scroll < 0) max_scroll = 0;
    g_ng[g_hover_group].scroll -= delta;
    if (g_ng[g_hover_group].scroll < 0) g_ng[g_hover_group].scroll = 0;
    if (g_ng[g_hover_group].scroll > max_scroll) {
        g_ng[g_hover_group].scroll = max_scroll;
    }
    gui_notify_invalidate();
    return 1;
}

/* 收起所有展开的组（点桌面空白处时调用）。 */
int gui_notify_collapse_all(void) {
    int changed = 0;
    for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
        if (g_ng[i].used && g_ng[i].expanded) {
            g_ng[i].expanded = 0;
            g_ng[i].scroll = 0;
            changed = 1;
        }
    }
    if (changed) gui_notify_invalidate();
    return changed;
}

/* ============================================================
 * 截图排除
 * ------------------------------------------------------------
 * 截图前调这里：把通知覆盖的区域按桌面重绘并立刻上屏，
 * 然后 dlg_capture 拷贝出来的就是"通知不存在"的桌面。
 * ============================================================ */

void gui_notify_repaint_background(void) {
    if (g_box_valid) {
        dirty_add(g_box.x - NF_MARGIN, g_box.y - NF_MARGIN,
                  g_box.w + NF_MARGIN * 2, g_box.h + NF_MARGIN * 2);
        g_box_valid = 0;
    }
    if (g_center_open) {
        ui_rect c = gui_notify_center_rect();
        dirty_add(c.x - 20, c.y - 20, c.w + 40, c.h + 40);
    }
    dirty_compact();
    gui_present_dirty();
}

/* ============================================================
 * 状态查询（测试与诊断）
 * ============================================================ */

int gui_notify_group_count(void) {
    int n = 0;
    for (int i = 0; i < NOTIFY_MAX_GROUPS; i++) {
        if (g_ng[i].used) n++;
    }
    return n;
}

/* 诊断：把当前浮层状态写进缓冲（串口/帮助命令用）。 */
void gui_notify_stats(char *out, int cap) {
    if (!out || cap <= 0) return;
    int p = 0;
    const char *head = "notify-ui: groups=";
    while (*head && p < cap - 1) out[p++] = *head++;
    out[p++] = (char)('0' + (gui_notify_group_count() % 10));
    const char *mid = " center=";
    while (*mid && p < cap - 1) out[p++] = *mid++;
    out[p++] = g_center_open ? '1' : '0';
    const char *tail = " suppressed=";
    while (*tail && p < cap - 1) out[p++] = *tail++;
    out[p++] = g_suppressed ? '1' : '0';
    out[p] = '\0';
}
