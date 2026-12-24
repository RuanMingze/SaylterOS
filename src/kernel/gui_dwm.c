/* gui_dwm.c - window manager / compositor: z-order, focus, drag, resize, decorations, damage merge, present. */

#include "gui_internal.h"
#include "net.h"
#include "gpu.h"
#include "sgds.h"
#include "vbe.h"

/* ---- 呈现性能计数（串口诊断用，见 gui.c 主循环） ---- */
uint32_t g_perf_render_us = 0;
uint32_t g_perf_blit_us = 0;
uint32_t g_perf_dirty_rects = 0;
uint32_t g_perf_dirty_px = 0;
int      g_perf_full = 0;

/* GuiWindow 的定义在 gui_internal.h：所有 GUI 模块共用同一份布局，
 * 这里不再重复声明，避免编译器/头文件顺序变化时出现重复定义。 */

struct GuiWindow g_wins[GUI_WIN_MAX];
int g_z_counter = 0;

/* ---- 原生应用窗口状态 ---- */
const GuiExternalHost *g_ext_host = 0;
int    g_ext_space_w = 960;
int    g_ext_space_h = 620;
char   g_ext_title[32] = "App";
ui_rect g_ext_content;
int    g_ext_content_valid = 0;

void dirty_all(void);
void dirty_add(int x, int y, int w, int h);
int g_focus = -1;
int g_dragging = -1;
int g_drag_dx = 0;
int g_drag_dy = 0;

/* 调整窗口大小：edge 用位标记，bit0 = 右边缘，bit1 = 下边缘，
 * 两者都置位就是右下角手柄。 */
int g_resizing = -1;
int g_resize_edge = 0;
ui_rect g_resize_start;
int g_resize_mx0 = 0;
int g_resize_my0 = 0;
ui_rect win_default_rect(int id) {
    ui_rect r;

    if (id == WIN_FILES) {
        r.w = 900;
        r.h = 600;
    } else if (id == WIN_EDITOR) {
        r.w = 960;
        r.h = 620;
    } else if (id == WIN_TERM) {
        r.w = 900;
        r.h = 600;
    } else if (id == WIN_BROWSER) {
        r.w = 1000;
        r.h = 660;
    } else if (id == WIN_SLYZ) {
        int w = 660;
        int h = 620;
        gui_slyz_req_size(&w, &h);
        r.w = w + 24;
        r.h = h + 90;
    } else if (id == WIN_TASKMGR) {
        r.w = 1040;
        r.h = 700;
    } else if (id == WIN_CALC) {
        r.w = 420;
        r.h = 560;
    } else if (id == WIN_MEDIA) {
        r.w = 600;
        r.h = 540;
    } else if (id == WIN_EXTERNAL) {
        r.w = g_ext_space_w + 20;
        r.h = g_ext_space_h + 66;
    } else {
        r.w = 640;
        r.h = 640;
    }

    int wl = gui_work_left(), wt = gui_work_top();
    int ww = gui_work_right() - wl, wh = gui_work_bottom() - wt;
    int avail_w = ww - 80;
    int avail_h = wh - 80;
    if (r.w > avail_w) r.w = avail_w;
    if (r.h > avail_h) r.h = avail_h;

    r.x = wl + (ww - r.w) / 2;
    r.y = wt + (wh - r.h) / 2;
    return r;
}

void win_open(int id) {
    if (!g_wins[id].open) {
        g_wins[id].open = 1;
        g_wins[id].r = win_default_rect(id);
        g_wins[id].maximized = 0;
        g_wins[id].minimized = 0;
        g_wins[id].fixed_size = 0;
    }
    g_wins[id].minimized = 0;
    g_wins[id].z = ++g_z_counter;
    g_wins[id].anim_t0 = net_now_ms();
    g_focus = id;
    gui_anim_touch();
}

/* 按内容区尺寸调整窗口。SLYZ 应用在 win.open 里声明自己需要多大，
 * 不同应用的布局差异很大（计算器 420x560、任务管理器 1040x700），
 * 统一用 640x640 会让文字越界。外框 = 内容 + 左右 10px、上下 56+10px。 */
void gui_slyz_resize_window(int win, int w, int h) {
    if (win < 0 || win >= GUI_WIN_MAX) return;

    int wl = gui_work_left(), wt = gui_work_top();
    int ww = gui_work_right() - wl, wh = gui_work_bottom() - wt;
    int avail_w = ww - 24;
    int avail_h = wh - 24;
    if (w < 240) w = 240;
    if (h < 160) h = 160;
    if (w + 20 > avail_w) w = avail_w - 20;
    if (h + 66 > avail_h) h = avail_h - 66;

    ui_rect r;
    r.w = w + 20;
    r.h = h + 66;
    r.x = wl + (ww - r.w) / 2;
    r.y = wt + (wh - r.h) / 2;
    if (r.x < wl + 4) r.x = wl + 4;
    if (r.y < wt + 4) r.y = wt + 4;

    if (!g_wins[win].open) {
        g_wins[win].open = 1;
        g_wins[win].maximized = 0;
        g_wins[win].minimized = 0;
        g_wins[win].z = ++g_z_counter;
        g_wins[win].anim_t0 = net_now_ms();
        g_focus = win;
        gui_anim_touch();
    }
    g_wins[win].r = r;
    dirty_all();
}

void win_focus(int id) {
    g_wins[id].z = ++g_z_counter;
    g_focus = id;
}

void win_close(int id) {
    if (gui_app_active(id)) {
        gui_app_stop(id);
    }
    /* 原生应用窗口：先摘掉宿主再通知，避免 close 回调里再次
     * 请求关闭造成递归。 */
    if (id == WIN_EXTERNAL && g_ext_host) {
        const GuiExternalHost *h = g_ext_host;
        g_ext_host = 0;
        g_ext_content_valid = 0;
        if (h->close) h->close();
    }
    /* 媒体播放器没有独立进程：窗口关闭就停止音频，避免后台
     * 继续播放却找不到控制入口。 */
    if (id == WIN_MEDIA) {
        audio_stop();
    }
    g_wins[id].open = 0;
    g_wins[id].z = 0;
    g_wins[id].maximized = 0;
    g_wins[id].minimized = 0;
    if (g_focus == id) g_focus = -1;
    if (g_dragging == id) g_dragging = -1;
    if (g_resizing == id) g_resizing = -1;
    if (id == WIN_FILES || id == WIN_EDITOR) gui_desk_refresh();
}

/* ============================================================
 * 原生应用窗口（GuiExternalHost）
 * ============================================================ */

int gui_external_open(const char *title, int w, int h,
                      const GuiExternalHost *host) {
    if (!host) return 0;
    g_ext_host = host;
    g_ext_space_w = w > 240 ? w : 240;
    g_ext_space_h = h > 160 ? h : 160;
    int n = 0;
    if (title) {
        while (title[n] && n < (int)sizeof(g_ext_title) - 1) {
            g_ext_title[n] = title[n];
            n++;
        }
    }
    g_ext_title[n] = '\0';
    g_ext_content_valid = 0;
    win_open(WIN_EXTERNAL);
    dirty_all();
    return 1;
}

void gui_external_close(void) {
    if (g_wins[WIN_EXTERNAL].open) {
        win_close(WIN_EXTERNAL);
    } else if (g_ext_host) {
        const GuiExternalHost *h = g_ext_host;
        g_ext_host = 0;
        g_ext_content_valid = 0;
        if (h->close) h->close();
    }
    dirty_all();
}

int gui_external_is_open(void) {
    return g_wins[WIN_EXTERNAL].open && g_ext_host != 0;
}

int gui_ext_content_bounds(int *x, int *y, int *w, int *h) {
    if (!g_ext_content_valid) return 0;
    if (x) *x = g_ext_content.x;
    if (y) *y = g_ext_content.y;
    if (w) *w = g_ext_content.w;
    if (h) *h = g_ext_content.h;
    return 1;
}

int gui_external_focused(void) {
    return g_wins[WIN_EXTERNAL].open && g_focus == WIN_EXTERNAL;
}

uint32_t gui_ext_width(void) {
    /* 窗口没打开时必须返回 0：TTY 会话里应用靠这个判断该走
     * 全屏 fb_* 后端，而不是画到不存在的窗口内容区。 */
    if (!g_wins[WIN_EXTERNAL].open) return 0;
    if (g_ext_content_valid && g_ext_content.w > 0) {
        return (uint32_t)g_ext_content.w;
    }
    return (uint32_t)g_ext_space_w;
}

uint32_t gui_ext_height(void) {
    if (!g_wins[WIN_EXTERNAL].open) return 0;
    if (g_ext_content_valid && g_ext_content.h > 0) {
        return (uint32_t)g_ext_content.h;
    }
    return (uint32_t)g_ext_space_h;
}

void gui_ext_invalidate(void) {
    /* 只标脏内容区：打字时不必重绘标题栏与阴影，逐个按键整窗重绘
     * 在 QEMU 的软件渲染下会明显掉帧。 */
    if (g_wins[WIN_EXTERNAL].open && g_ext_content_valid) {
        dirty_add(g_ext_content.x, g_ext_content.y,
                  g_ext_content.w, g_ext_content.h);
    }
}

void gui_ext_request_close(void) {
    gui_external_close();
}

void gui_ext_fill_rect(int x, int y, int w, int h, uint32_t color) {
    if (!g_ext_content_valid || w <= 0 || h <= 0) return;
    int x0 = g_ext_content.x + x;
    int y0 = g_ext_content.y + y;
    int x1 = x0 + w;
    int y1 = y0 + h;
    if (x0 < g_ext_content.x) x0 = g_ext_content.x;
    if (y0 < g_ext_content.y) y0 = g_ext_content.y;
    if (x1 > g_ext_content.x + g_ext_content.w) {
        x1 = g_ext_content.x + g_ext_content.w;
    }
    if (y1 > g_ext_content.y + g_ext_content.h) {
        y1 = g_ext_content.y + g_ext_content.h;
    }
    if (x1 <= x0 || y1 <= y0) return;
    vbe_fill_rect((uint16_t)x0, (uint16_t)y0,
                  (uint16_t)(x1 - x0), (uint16_t)(y1 - y0), color);
}

int gui_ext_draw_cell(int x, int y, int cw, int ch,
                      uint32_t cp, uint32_t fg) {
    if (!g_ext_content_valid) return 0;
    int x0 = g_ext_content.x + x;
    int y0 = g_ext_content.y + y;
    if (x0 + cw <= g_ext_content.x || y0 + ch <= g_ext_content.y) return 0;
    if (x0 >= g_ext_content.x + g_ext_content.w) return 0;
    if (y0 >= g_ext_content.y + g_ext_content.h) return 0;
    vbe_push_clip(g_ext_content.x, g_ext_content.y,
                  g_ext_content.w, g_ext_content.h);
    int r = slyertype_draw_cell_buf(x0, y0, cw, ch, cp, fg);
    vbe_pop_clip();
    return r;}

/* 外部应用窗口的文字 / 边框 / 直线：与 gui_ext_fill_rect 一样，
 * 坐标相对内容区，绘制前把裁剪矩形钉在内容区上。
 * 供 PE 图形应用（user32 子集的 GDI 原语）与原生模块共用。 */
void gui_ext_draw_text(int x, int y, const char *s, uint32_t fg) {
    if (!g_ext_content_valid || !s || !*s) return;
    int px = g_ext_content.x + x;
    int py = g_ext_content.y + y;
    if (px >= g_ext_content.x + g_ext_content.w) return;
    if (py >= g_ext_content.y + g_ext_content.h) return;
    if (py + 32 <= g_ext_content.y) return;
    vbe_push_clip(g_ext_content.x, g_ext_content.y,
                  g_ext_content.w, g_ext_content.h);
    ui_text_transparent(px, py, s, fg);
    vbe_pop_clip();
}

void gui_ext_draw_frame(int x, int y, int w, int h, uint32_t color) {
    if (!g_ext_content_valid || w <= 0 || h <= 0) return;
    gui_ext_fill_rect(x, y, w, 1, color);
    gui_ext_fill_rect(x, y + h - 1, w, 1, color);
    gui_ext_fill_rect(x, y, 1, h, color);
    gui_ext_fill_rect(x + w - 1, y, 1, h, color);
}

void gui_ext_draw_line(int x0, int y0, int x1, int y1, uint32_t color) {
    if (!g_ext_content_valid) return;
    vbe_push_clip(g_ext_content.x, g_ext_content.y,
                  g_ext_content.w, g_ext_content.h);
    ui_line(g_ext_content.x + x0, g_ext_content.y + y0,
            g_ext_content.x + x1, g_ext_content.y + y1, color);
    vbe_pop_clip();
}

/* 最小化：保留 open 与内容，只从桌面与命中测试里移除；
 * 任务栏的窗口按钮仍然可点，点一下还原。 */
void win_minimize(int id) {
    g_wins[id].minimized = 1;
    if (g_focus == id) g_focus = -1;
    if (g_dragging == id) g_dragging = -1;
    if (g_resizing == id) g_resizing = -1;
}

void win_restore_from_min(int id) {
    g_wins[id].minimized = 0;
    g_wins[id].anim_t0 = net_now_ms();
    gui_anim_touch();
}

static ui_rect win_max_rect(void) {
    ui_rect r;
    int wl = gui_work_left(), wt = gui_work_top();
    r.x = wl + 8;
    r.y = wt + 8;
    r.w = gui_work_right() - wl - 16;
    r.h = gui_work_bottom() - wt - 16;
    return r;
}

void win_toggle_max(int id) {
    struct GuiWindow *w = &g_wins[id];

    /* 固定尺寸窗口不接受最大化：winver 这类对话框的版式是按
     * 内容算好的，铺满屏幕只会把文字拉到边角。 */
    if (w->fixed_size) return;

    if (w->maximized) {
        w->r = w->restore;
        w->maximized = 0;
    } else {
        w->restore = w->r;
        w->r = win_max_rect();
        w->maximized = 1;
    }

    w->minimized = 0;
    win_focus(id);
}

/* 应用请求"固定尺寸"：禁止边缘缩放与最大化。
 * winver 这类对话框的版式按内容算好，允许拉伸只会让文字贴边。
 * 由 Slyz3 应用的 win.fixed(1) 触发，窗口重开时清零。 */
void gui_set_window_fixed(int id, int on) {
    if (id < 0 || id >= GUI_WIN_MAX) return;
    g_wins[id].fixed_size = on ? 1 : 0;
}

ui_rect win_content_rect(const ui_rect *r) {    ui_rect c;
    c.x = r->x + 10;
    c.y = r->y + 56;
    c.w = r->w - 20;
    c.h = r->h - 66;
    return c;
}

ui_rect win_close_rect(const ui_rect *r) {
    ui_rect c;
    c.w = 36;
    c.h = 34;
    c.x = r->x + r->w - 50;
    c.y = r->y + 9;
    return c;
}

ui_rect win_max_btn_rect(const ui_rect *r) {
    ui_rect c;
    c.w = 36;
    c.h = 34;
    c.x = r->x + r->w - 50 - 42;
    c.y = r->y + 9;
    return c;
}

ui_rect win_min_btn_rect(const ui_rect *r) {
    ui_rect c;
    c.w = 36;
    c.h = 34;
    c.x = r->x + r->w - 50 - 84;
    c.y = r->y + 9;
    return c;
}

/* 右下角调整手柄：18x18，画三条斜线作为视觉提示 */
ui_rect win_grip_rect(const ui_rect *r) {
    ui_rect c;
    c.w = 18;
    c.h = 18;
    c.x = r->x + r->w - 18;
    c.y = r->y + r->h - 18;
    return c;
}

/* 判定鼠标落在窗口的哪个调整边上；0 表示不在调整区 */
int win_resize_edge_at(const ui_rect *r, int x, int y, int maximized) {
    if (maximized) return 0;

    int edge = 0;

    if (x >= r->x + r->w - 8 && x < r->x + r->w &&
        y >= r->y + 52 && y < r->y + r->h) {
        edge |= 1;
    }
    if (y >= r->y + r->h - 8 && y < r->y + r->h &&
        x >= r->x + 8 && x < r->x + r->w) {
        edge |= 2;
    }

    return edge;
}

int win_topmost_at(int x, int y) {
    int best = -1;
    int best_z = -1;

    for (int i = 0; i < GUI_WIN_MAX; i++) {
        if (!g_wins[i].open || g_wins[i].minimized) continue;
        if (g_point_in(&g_wins[i].r, x, y) && g_wins[i].z > best_z) {
            best_z = g_wins[i].z;
            best = i;
        }
    }
    return best;
}
/* ============================================================
 * 标题栏文本排版
 * ------------------------------------------------------------
 * 标题过长时按可用像素宽度截断并补 "..."，不再让字体被窗口
 * 边框"硬切"（那种截断看起来像渲染坏了，而不是省略）。
 * 字符格与桌面一致：ASCII 16px、CJK 32px。
 * ============================================================ */

static int win_title_cp_width(uint32_t cp) {
    return (cp >= 0x2E80u) ? 32 : 16;
}

static int win_title_utf8(const char *s, uint32_t *cp) {
    const uint8_t *p = (const uint8_t *)s;

    if (p[0] < 0x80u) {
        *cp = p[0];
        return 1;
    }
    if ((p[0] & 0xE0u) == 0xC0u && p[1]) {
        *cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        return 2;
    }
    if ((p[0] & 0xF0u) == 0xE0u && p[1] && p[2]) {
        *cp = ((uint32_t)(p[0] & 0x0Fu) << 12) |
              ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
        return 3;
    }
    if ((p[0] & 0xF8u) == 0xF0u && p[1] && p[2] && p[3]) {
        *cp = ((uint32_t)(p[0] & 0x07u) << 18) |
              ((uint32_t)(p[1] & 0x3Fu) << 12) |
              ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
        return 4;
    }
    *cp = '?';
    return 1;
}

static void win_title_text(int x, int y, const char *s, int max_px, uint32_t color) {
    if (!s || !s[0] || max_px <= 0) return;

    int total = 0;
    const char *p = s;
    while (*p) {
        uint32_t cp;
        int b = win_title_utf8(p, &cp);
        total += win_title_cp_width(cp);
        p += b;
    }

    if (total <= max_px) {
        ui_text_transparent(x, y, s, color);
        return;
    }

    /* 给 "..." 预留三个 ASCII 字符格；预算太小时只画省略号。 */
    int budget = max_px - 3 * 16;
    if (budget < 0) budget = 0;

    char buf[128];
    int used = 0;
    int out = 0;
    p = s;
    while (*p) {
        uint32_t cp;
        int b = win_title_utf8(p, &cp);
        int w = win_title_cp_width(cp);
        if (used + w > budget) break;
        if (out + b >= (int)sizeof(buf) - 4) break;
        for (int k = 0; k < b; k++) buf[out++] = p[k];
        used += w;
        p += b;
    }
    buf[out++] = '.';
    buf[out++] = '.';
    buf[out++] = '.';
    buf[out] = '\0';

    ui_text_transparent(x, y, buf, color);
}

void gui_window_frame(int id, const ui_theme *t) {
    ui_rect r = g_wins[id].r;

    ui_shadow(r, 16, 10);
    /* 窗口体走材质面板：材质可用时是壁纸模糊 + 主题色 214/255，
     * 不可用时自动退回原来的渐变 + 不透明填充。不再单独画
     * ui_round_gradient——玻璃本身带壁纸的明暗层次，再叠线性渐变
     * 会把材质的细节压平，看起来像半透明色块而不是玻璃。 */
    ui_round_panel_glass(r, 16,
                         (g_focus == id) ? C_ACCENT2 : C_BORDER,
                         C_WIN_BG, 140);

    /* 标题栏 */
    ui_rect title = { r.x + 2, r.y + 2, r.w - 4, 50 };
    ui_round_fill_glass(title, 14,
                        (g_focus == id) ? g_pal.title_active : C_TITLE, 92);
    ui_hline(r.x + 16, r.y + 52, r.w - 32, C_BORDER);

    int ix = r.x + 18;
    int iy = r.y + 15;
    /* 标题栏图标与任务栏/搜索面板共用同一套查找顺序：
     * 内嵌 ICON 段 → 同名 .slyo/.png → system\icons → 矢量回退。 */
    gui_icon_draw(id, ix, iy, 24, C_ACCENT3);

    /* 标题优先取应用自己声明的名字（Slyz3 的 win.open / 外部宿主），
     * 没有再回退到内置窗口的固定名称。
     *
     * 这里原来只对 WIN_SLYZ 取自定义标题，其余一律走三元链、兜底是
     * "Settings"；新增 WIN_SLYZVER 时就会掉进兜底，About 窗口顶着
     * "Settings" 的标题。改成"先问应用、再查内置表"，新增窗口不会
     * 再默默继承错误标题。 */
    const char *custom_title = gui_app_title(id);
    if (!custom_title && id == WIN_EXTERNAL) custom_title = g_ext_title;
    /* 浏览器是内核内嵌窗口，没有 Slyz3 应用标题，加载状态由它自己
     * 提供：Loading/Error 时标题栏直接反映请求状态。 */
    if (!custom_title && id == WIN_BROWSER) custom_title = gui_browser_title();
    const char *title_text = custom_title ? custom_title :
                             id == WIN_FILES ? "Files" :
                             id == WIN_EDITOR ? "Text Editor" :
                             id == WIN_TERM ? "Terminal" :
                             id == WIN_BROWSER ? "Browser" :
                             id == WIN_SLYZ ? "Slyz App" :
                             id == WIN_TASKMGR ? "Task Manager" :
                             id == WIN_CALC ? "Calculator" :
                             id == WIN_SLYZVER ? "About" :
                             id == WIN_MEDIA ? "Media Player" : "Settings";
    /* 右侧最小化/最大化/关闭三连按钮占 134px，左侧图标 54px，
     * 再留 6px 呼吸空间，剩下的才是标题的可用宽度。 */
    int title_max = r.w - 54 - 140;
    win_title_text(r.x + 54, r.y + 10, title_text, title_max, C_TEXT);

    ui_rect cr = win_close_rect(&r);
    int cr_hover = g_point_in(&cr, g_mx, g_my);
    hunt_add(cr);
    ui_round_fill(cr, 8, cr_hover ? C_ERR : C_PANEL2);
    icon_close(cr.x + 8, cr.y + 7, 20, cr_hover ? 0xFFFFFF : C_DIM);

    ui_rect mr = win_max_btn_rect(&r);
    int mr_hover = g_point_in(&mr, g_mx, g_my);
    hunt_add(mr);
    ui_round_fill(mr, 8, mr_hover ? C_ACCENT2 : C_PANEL2);
    if (g_wins[id].maximized) {
        icon_restore(mr.x + 8, mr.y + 7, 20, mr_hover ? 0xFFFFFF : C_DIM);
    } else {
        icon_maximize(mr.x + 8, mr.y + 7, 20, mr_hover ? 0xFFFFFF : C_DIM);
    }

    ui_rect nr = win_min_btn_rect(&r);
    int nr_hover = g_point_in(&nr, g_mx, g_my);
    hunt_add(nr);
    ui_round_fill(nr, 8, nr_hover ? C_ACCENT2 : C_PANEL2);
    icon_minimize(nr.x + 8, nr.y + 7, 20, nr_hover ? 0xFFFFFF : C_DIM);

    /* 内容区完全交给内置应用：dwm 只负责边框、标题栏与层级。
     * 以后把内置应用换成独立进程时，这里只需要改成一个 surface 提交。 */
    ui_rect c = win_content_rect(&r);
    gui_app_content_render(id, t, c);

    /* 右下角调整手柄：三条斜线，最大化的窗口不显示 */
    if (!g_wins[id].maximized) {
        ui_rect grip = win_grip_rect(&r);
        int grip_hover = g_point_in(&grip, g_mx, g_my);
        hunt_add(grip);

        uint32_t gc = grip_hover ? C_ACCENT3 : C_BORDER;
        for (int k = 0; k < 3; k++) {
            int off = 5 + k * 4;
            ui_line(grip.x + off, grip.y + grip.h - 4,
                    grip.x + grip.w - 4, grip.y + off, gc);
        }
    }

}
/* ---------- 桌面整体渲染 ---------- */

static int gui_window_zorder(int *order) {
    int n = 0;
    for (int i = 0; i < GUI_WIN_MAX; i++) {
        if (g_wins[i].open && !g_wins[i].minimized) order[n++] = i;
    }
    for (int i = 1; i < n; i++) {
        int v = order[i];
        int j = i - 1;
        while (j >= 0 && g_wins[order[j]].z > g_wins[v].z) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = v;
    }
    return n;
}

void gui_desktop_render(void) {
    gui_background();

    /* 桌面图标位于窗口之下：窗口是前景应用，绝不能被子图标盖住。
     * 顺序必须与 gui_render_dirty_surfaces 完全一致，否则全屏刷新与
     * 局部刷新会得到不同的层级结果。 */
    gui_desk_render();

    /* 窗口按 z 值从低到高绘制 */
    int order[GUI_WIN_MAX];
    int n = gui_window_zorder(order);
    for (int i = 0; i < n; i++) {
        int id = order[i];
        uint32_t t0 = g_wins[id].anim_t0;
        int animating = gui_anim_enabled() && t0 != 0 &&
                        (net_now_ms() - t0) < 170u;

        ui_rect pad = { g_wins[id].r.x - GUI_SHADOW_PAD,
                        g_wins[id].r.y - GUI_SHADOW_PAD,
                        g_wins[id].r.w + GUI_SHADOW_PAD * 2,
                        g_wins[id].r.h + GUI_SHADOW_PAD * 2 };
        uint32_t *under = animating ? gui_anim_begin(pad) : 0;

        gui_window_frame(id, &g_theme);

        if (under) gui_anim_end(gui_anim_alpha(t0, 170));
    }

    gui_taskbar_render();

    if (g_search_open) gui_search_panel_render();
    if (g_user_menu) gui_user_menu_render();
    if (g_power_menu) gui_power_menu_render();
    if (g_net_menu) gui_net_menu_render();
    if (g_time_menu) gui_time_menu_render();
    if (g_tb_overflow) gui_tb_overflow_render();
    if (g_tb_menu) gui_tb_menu_render();

    /* 模态对话框与底部提示永远在最上层 */
    gui_dialog_render();
    /* 通知浮层压在窗口与任务栏之上、内核提示条之下：
     * 通知是"应用发来的东西"，内核自己的提示（保存成功之类）
     * 比它更接近系统层，所以通知先画、提示后画。 */
    gui_notify_render();
    gui_toast_render();
    /* 内核电源菜单（Alt+F4）：整屏重绘路径也要画 */
    gui_kpower_menu_render();
    /* GUI 终端模态输入框 */
    gui_modal_render();
}

/* ============================================================
 * 动态脏矩形
 * ------------------------------------------------------------
 * 全屏 blit（1024x768 约 78 万像素）是旧版卡顿的主因。现在每帧只
 * 收集真正变化的矩形，重绘时用 vbe_set_clip 把整棵场景树的绘制限
 * 制在单个矩形内，表面包围盒与当前裁剪不相交就整块跳过，最后逐
 * 矩形 vbe_swap_rect 上屏。
 *
 * 画面不残留脏点由三层保证：
 *   1. 每个改变外观的事件都显式 dirty_add 出它影响的区域；
 *   2. 状态指纹兜底：结构性状态变了但没人标脏时退化成全屏刷新；
 *   3. 光标单独走"擦-重绘-画"路径，并与脏矩形一起上屏。
 * ============================================================ */

#define GUI_DIRTY_MAX 12
#define GUI_SHADOW_PAD 20

ui_rect g_dirty[GUI_DIRTY_MAX];
int g_dirty_count = 0;
int g_dirty_full = 0;
int g_redraw_all_pending = 0;

/* ---- 仅上屏矩形 ----
 * 拖动窗口时新位置的像素是直接从旧位置搬过来的，不能再走"背景 →
 * 窗口"的重绘流程（会把搬好的像素盖掉）。这里单独记一组只 blit
 * 上屏、不参与场景重绘的矩形。 */
#define GUI_SWAP_EXTRA_MAX 8
static ui_rect g_swap_extra[GUI_SWAP_EXTRA_MAX];
static int g_swap_extra_count = 0;

void gui_present_extra_add(int x, int y, int w, int h) {
    if (g_dirty_full || w <= 0 || h <= 0) return;

    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > gW) w = gW - x;
    if (y + h > gH) h = gH - y;
    if (w <= 0 || h <= 0) return;

    ui_rect r = { x, y, w, h };

    /* 与已有矩形相交就合并，减少重复 blit */
    for (int i = 0; i < g_swap_extra_count; i++) {
        ui_rect *e = &g_swap_extra[i];
        if (r.x + r.w < e->x || e->x + e->w < r.x ||
            r.y + r.h < e->y || e->y + e->h < r.y) {
            continue;
        }
        int x0 = r.x < e->x ? r.x : e->x;
        int y0 = r.y < e->y ? r.y : e->y;
        int x1 = r.x + r.w > e->x + e->w ? r.x + r.w : e->x + e->w;
        int y1 = r.y + r.h > e->y + e->h ? r.y + r.h : e->y + e->h;
        e->x = x0;
        e->y = y0;
        e->w = x1 - x0;
        e->h = y1 - y0;
        return;
    }

    if (g_swap_extra_count >= GUI_SWAP_EXTRA_MAX) return;
    g_swap_extra[g_swap_extra_count++] = r;
}

void dirty_reset(void) {
    g_dirty_count = 0;
    g_dirty_full = 0;
    g_swap_extra_count = 0;
}

/* 应用通过 cfg.set 改了壁纸/头像后调用：下一帧丢弃局部脏矩形，
 * 整屏重绘，避免只刷新设置窗口而桌面背景保持旧图。 */
void gui_request_redraw_all(void) {
    g_redraw_all_pending = 1;
}

void dirty_all(void) {
    g_dirty_full = 1;
    g_dirty_count = 0;
}

int dirty_is_full(void) {
    return g_dirty_full;
}

static int g_rect_touch(const ui_rect *a, const ui_rect *b) {
    return !(a->x + a->w < b->x || b->x + b->w < a->x ||
             a->y + a->h < b->y || b->y + b->h < a->y);
}

void dirty_add(int x, int y, int w, int h) {
    if (g_dirty_full || w <= 0 || h <= 0) return;

    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > gW) w = gW - x;
    if (y + h > gH) h = gH - y;
    if (w <= 0 || h <= 0) return;

    ui_rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;

    for (int i = 0; i < g_dirty_count; i++) {
        ui_rect *d = &g_dirty[i];
        if (!g_rect_touch(d, &r)) continue;

        int x0 = (d->x < r.x) ? d->x : r.x;
        int y0 = (d->y < r.y) ? d->y : r.y;
        int x1 = (d->x + d->w > r.x + r.w) ? d->x + d->w : r.x + r.w;
        int y1 = (d->y + d->h > r.y + r.h) ? d->y + d->h : r.y + r.h;

        int merged = (x1 - x0) * (y1 - y0);
        int apart = d->w * d->h + r.w * r.h;

        /* 对角合并会把面积放大好几倍，宁可多留一块独立矩形 */
        if (merged > apart + apart / 2 + 24576) continue;

        d->x = x0;
        d->y = y0;
        d->w = x1 - x0;
        d->h = y1 - y0;
        return;
    }

    if (g_dirty_count >= GUI_DIRTY_MAX) {
        dirty_all();
        return;
    }
    g_dirty[g_dirty_count++] = r;
}

void dirty_add_rect(const ui_rect *r) {
    dirty_add(r->x, r->y, r->w, r->h);
}

void dirty_add_padded(const ui_rect *r, int pad) {
    dirty_add(r->x - pad, r->y - pad, r->w + pad * 2, r->h + pad * 2);
}

/* 标脏 old 中不与 keep 重叠的部分（拖动时只擦窗口让出来的旧区域）。
 * 把它拆成"上/下/左/右"四条带，避免把已搬好的新窗口像素盖掉。 */
void dirty_add_rect_sub(const ui_rect *o, const ui_rect *keep) {
    int ox0 = o->x, oy0 = o->y;
    int ox1 = o->x + o->w, oy1 = o->y + o->h;
    int kx0 = keep->x, ky0 = keep->y;
    int kx1 = keep->x + keep->w, ky1 = keep->y + keep->h;

    /* 完全不相交：整块都要重绘 */
    if (kx1 <= ox0 || kx0 >= ox1 || ky1 <= oy0 || ky0 >= oy1) {
        dirty_add_rect(o);
        return;
    }

    /* 上方条带 */
    if (ky0 > oy0) {
        dirty_add(ox0, oy0, ox1 - ox0, ky0 - oy0);
    }
    /* 下方条带 */
    if (ky1 < oy1) {
        dirty_add(ox0, ky1, ox1 - ox0, oy1 - ky1);
    }

    /* 中间高度带的左右两条 */
    int my0 = ky0 > oy0 ? ky0 : oy0;
    int my1 = ky1 < oy1 ? ky1 : oy1;
    if (my1 > my0) {
        if (kx0 > ox0) {
            dirty_add(ox0, my0, kx0 - ox0, my1 - my0);
        }
        if (kx1 < ox1) {
            dirty_add(kx1, my0, ox1 - kx1, my1 - my0);
        }
    }
}

/* 多个矩形互相重叠时反复合并，减少渲染与上屏次数 */
void dirty_compact(void) {
    int i = 0;
    while (i < g_dirty_count) {
        int merged = 0;
        for (int j = i + 1; j < g_dirty_count; j++) {
            ui_rect *a = &g_dirty[i];
            ui_rect *b = &g_dirty[j];
            if (!g_rect_touch(a, b)) continue;

            int x0 = (a->x < b->x) ? a->x : b->x;
            int y0 = (a->y < b->y) ? a->y : b->y;
            int x1 = (a->x + a->w > b->x + b->w) ? a->x + a->w : b->x + b->w;
            int y1 = (a->y + a->h > b->y + b->h) ? a->y + a->h : b->y + b->h;

            int merged_area = (x1 - x0) * (y1 - y0);
            int apart = a->w * a->h + b->w * b->h;
            if (merged_area > apart + apart / 2 + 24576) continue;

            a->x = x0;
            a->y = y0;
            a->w = x1 - x0;
            a->h = y1 - y0;
            g_dirty[j] = g_dirty[g_dirty_count - 1];
            g_dirty_count--;
            merged = 1;
            break;
        }
        if (!merged) i++;
    }
}

/* 鼠标移动后：只重绘"旧指针命中的 hover 控件"与"新指针命中的"。
 * g_hunt_prev 是上一帧渲染时登记的控件矩形，正好对应屏幕上当前的
 * 高亮状态，所以用它判断需要擦除的旧高亮。 */
void dirty_hover_scan(int old_x, int old_y, int x, int y) {
    for (int i = 0; i < g_hunt_prev_count; i++) {
        const ui_rect *r = &g_hunt_prev[i];
        if (g_point_in(r, old_x, old_y) || g_point_in(r, x, y)) {
            dirty_add_rect(r);
        }
    }
}

void dirty_window(int id) {
    if (id < 0 || id >= GUI_WIN_MAX) return;
    if (!g_wins[id].open) return;
    dirty_add_padded(&g_wins[id].r, GUI_SHADOW_PAD);
}

/* 鼠标所在表面（点击后没有结构性变化时只重绘这一块） */
void dirty_surface_at(int x, int y) {
    if (g_search_open) {
        ui_rect p = search_panel_rect();
        if (g_point_in(&p, x, y)) {
            dirty_add_padded(&p, 18);
            return;
        }
    }
    if (g_user_menu) {
        ui_rect p = user_menu_rect();
        if (g_point_in(&p, x, y)) {
            dirty_add_padded(&p, 18);
            return;
        }
    }
    if (g_power_menu) {
        ui_rect p = power_menu_rect();
        if (g_point_in(&p, x, y)) {
            dirty_add_padded(&p, 18);
            return;
        }
    }
    if (g_net_menu) {
        ui_rect p = net_menu_rect();
        if (g_point_in(&p, x, y)) {
            dirty_add_padded(&p, 18);
            return;
        }
    }
    if (gui_in_taskbar(x, y)) {
        if (gui_tb_pos() == GUI_TB_LEFT) {
            dirty_add(0, 0, GUI_TASKBAR_W, gH);
        } else if (gui_tb_pos() == GUI_TB_RIGHT) {
            dirty_add(gW - GUI_TASKBAR_W, 0, GUI_TASKBAR_W, gH);
        } else {
            dirty_add(0, gui_taskbar_bar_y(), gW, GUI_TASKBAR_H);
        }
        return;
    }

    int id = win_topmost_at(x, y);
    if (id >= 0) {
        dirty_window(id);
        return;
    }

    /* 桌面空白：中央那块空桌面提示可能被点亮 */
    dirty_add(gui_work_left(), gui_work_top() +
              (gui_work_bottom() - gui_work_top()) / 2 - 100,
              gui_work_right() - gui_work_left(), 160);
}

/* 当前裁剪矩形与给定包围盒是否相交 */
static int gui_clip_hit(const ui_rect *r) {
    if (!vbe_clip_active()) return 1;

    int cx = 0;
    int cy = 0;
    int cw = 0;
    int ch = 0;
    vbe_get_clip(&cx, &cy, &cw, &ch);

    return !(r->x + r->w <= cx || cx + cw <= r->x ||
             r->y + r->h <= cy || cy + ch <= r->y);
}

int dirty_rect_count(void) {
    return g_dirty_full ? 0 : g_dirty_count;
}

void dirty_rect_get(int index, ui_rect *out) {
    if (!out || index < 0 || index >= g_dirty_count) return;
    *out = g_dirty[index];
}

/* 把"旧光标 + 全部脏矩形 + 新光标"依次上屏。
 * 旧光标位置已经被 gui_cursor_erase 恢复成背景，必须单独刷一次。
 *
 * 这里是最典型的批处理场景：一帧可能有一两个脏窗口、若干拖动附加区
 * 和两次光标，逐条提交会让每个矩形都吃一次宿主往返。包在
 * gpu_batch_begin/end 里之后，整帧只 notify 一次、只等一条 fence。 */
void dirty_swap_all(int old_cx, int old_cy) {
    gpu_batch_begin();

    if (old_cx >= 0) {
        vbe_swap_rect((uint16_t)old_cx, (uint16_t)old_cy,
                      GUI_CURSOR_W, GUI_CURSOR_H);
    }

    int n = dirty_rect_count();
    for (int i = 0; i < n; i++) {
        ui_rect r;
        dirty_rect_get(i, &r);
        vbe_swap_rect((uint16_t)r.x, (uint16_t)r.y,
                      (uint16_t)r.w, (uint16_t)r.h);
    }

    /* 拖动时新位置的像素由搬移产生，没有对应脏矩形，单独上屏 */
    for (int i = 0; i < g_swap_extra_count; i++) {
        vbe_swap_rect((uint16_t)g_swap_extra[i].x,
                      (uint16_t)g_swap_extra[i].y,
                      (uint16_t)g_swap_extra[i].w,
                      (uint16_t)g_swap_extra[i].h);
    }

    vbe_swap_rect((uint16_t)g_mx, (uint16_t)g_my,
                  GUI_CURSOR_W, GUI_CURSOR_H);

    /* 异步提交：这一帧的宿主往返与下一帧的渲染/输入处理重叠。 */
    gpu_batch_end_async();
}

/* 对每个脏矩形重绘一次场景树，绘制被裁剪在矩形内 */
void gui_render_dirty_surfaces(void) {
    int order[GUI_WIN_MAX];
    int n = gui_window_zorder(order);

    for (int i = 0; i < g_dirty_count; i++) {
        ui_rect d = g_dirty[i];
        vbe_set_clip(d.x, d.y, d.w, d.h);

        gui_background();
        gui_desk_render();

        for (int k = 0; k < n; k++) {
            ui_rect box = g_wins[order[k]].r;
            box.x -= GUI_SHADOW_PAD;
            box.y -= GUI_SHADOW_PAD;
            box.w += GUI_SHADOW_PAD * 2;
            box.h += GUI_SHADOW_PAD * 2;
            if (!gui_clip_hit(&box)) continue;

            int id = order[k];
            uint32_t t0 = g_wins[id].anim_t0;
            int animating = gui_anim_enabled() && t0 != 0 &&
                            (net_now_ms() - t0) < 170u;
            uint32_t *under = animating ? gui_anim_begin(box) : 0;

            gui_window_frame(id, &g_theme);

            if (under) gui_anim_end(gui_anim_alpha(t0, 170));
        }

        ui_rect tb;
        if (gui_tb_pos() == GUI_TB_LEFT) {
            tb = (ui_rect){ 0, 0, GUI_TASKBAR_W, gH };
        } else if (gui_tb_pos() == GUI_TB_RIGHT) {
            tb = (ui_rect){ gW - GUI_TASKBAR_W, 0, GUI_TASKBAR_W, gH };
        } else {
            tb = (ui_rect){ 0, gui_taskbar_bar_y(), gW, GUI_TASKBAR_H };
        }
        if (gui_clip_hit(&tb)) gui_taskbar_render();

        if (g_search_open) {
            ui_rect p = search_panel_rect();
            if (gui_clip_hit(&p)) gui_search_panel_render();
        }
        if (g_user_menu) {
            ui_rect p = user_menu_rect();
            if (gui_clip_hit(&p)) gui_user_menu_render();
        }
        if (g_power_menu) {
            ui_rect p = power_menu_rect();
            if (gui_clip_hit(&p)) gui_power_menu_render();
        }
        if (g_net_menu) {
            ui_rect p = net_menu_rect();
            if (gui_clip_hit(&p)) gui_net_menu_render();
        }
        if (g_time_menu) {
            ui_rect p = time_menu_rect();
            if (gui_clip_hit(&p)) gui_time_menu_render();
        }
        if (g_tb_overflow) {
            ui_rect p = tb_overflow_rect();
            if (gui_clip_hit(&p)) gui_tb_overflow_render();
        }
        if (g_tb_menu) {
            ui_rect p = tb_menu_rect();
            if (gui_clip_hit(&p)) gui_tb_menu_render();
        }

        /* 输入法候选窗永远画在最上层 */
        if (gui_ime_active()) {
            ui_rect ip = gui_ime_rect();
            ui_rect hit = { ip.x - 4, ip.y - 4, ip.w + 8, ip.h + 8 };
            if (gui_clip_hit(&hit)) gui_ime_render();
        }

        /* 模态对话框/提示覆盖包括候选窗在内的一切 */
        gui_dialog_render();
        gui_toast_render();
        /* 电源菜单是最顶层的内核覆盖层（Alt+F4 在桌面触发） */
        gui_kpower_menu_render();

        vbe_clear_clip();
    }
}

void gui_window_click(int id, int x, int y) {
    ui_rect r = g_wins[id].r;

    ui_rect close_r = win_close_rect(&r);
    if (g_point_in(&close_r, x, y)) {
        gui_window_request_close(id);
        return;
    }

    ui_rect max_r = win_max_btn_rect(&r);
    if (g_point_in(&max_r, x, y)) {
        win_toggle_max(id);
        return;
    }

    ui_rect min_r = win_min_btn_rect(&r);
    if (g_point_in(&min_r, x, y)) {
        win_minimize(id);
        return;
    }

    /* 边缘/角落调整大小优先于拖动与内容点击。
     * 固定尺寸窗口把"禁止缩放"并进同一个判断，避免再抄一份分支。 */
    int edge = win_resize_edge_at(&r, x, y,
                                  g_wins[id].maximized || g_wins[id].fixed_size);
    if (edge) {
        win_focus(id);
        g_resizing = id;
        g_resize_edge = edge;
        g_resize_start = r;
        g_resize_mx0 = x;
        g_resize_my0 = y;
        return;
    }

    if (y >= r.y && y < r.y + 52) {
        win_focus(id);
        /* 最大化时标题栏不拖动，避免把窗口拖成"半出屏"的怪状态 */
        if (!g_wins[id].maximized) {
            g_dragging = id;
            g_drag_dx = x - r.x;
            g_drag_dy = y - r.y;
        }
        return;
    }

    win_focus(id);

    ui_rect c = win_content_rect(&r);
    gui_app_content_click(id, c, x, y);
}
static uint32_t g_sig_mix(uint32_t h, uint32_t v) {
    h ^= v;
    h *= 16777619u;
    return h;
}

uint32_t gui_state_sig(void) {
    uint32_t h = 2166136261u;

    h = g_sig_mix(h, (uint32_t)(g_focus + 1));
    h = g_sig_mix(h, (uint32_t)g_search_open);
    h = g_sig_mix(h, (uint32_t)g_user_menu);
    h = g_sig_mix(h, (uint32_t)g_power_menu);
    h = g_sig_mix(h, (uint32_t)g_net_menu);
    h = g_sig_mix(h, (uint32_t)g_time_menu);
    h = g_sig_mix(h, (uint32_t)g_tb_overflow);
    h = g_sig_mix(h, (uint32_t)g_tb_menu);
    h = g_sig_mix(h, (uint32_t)g_fm_modal);
    h = g_sig_mix(h, (uint32_t)g_ed_ask_save);
    h = g_sig_mix(h, (uint32_t)g_desk_menu);
    h = g_sig_mix(h, (uint32_t)g_desk_prompt);
    h = g_sig_mix(h, (uint32_t)(g_desk_click_idx + 1));
    h = g_sig_mix(h, (uint32_t)g_desk_count);

    for (int i = 0; i < GUI_WIN_MAX; i++) {
        h = g_sig_mix(h, (uint32_t)(g_wins[i].open ? (g_wins[i].z + 1) : 0));
        h = g_sig_mix(h, (uint32_t)g_wins[i].maximized);
        h = g_sig_mix(h, (uint32_t)g_wins[i].minimized);
    }

    return h;
}

/* 键盘输入影响的表面：搜索面板 / 焦点窗口 */
void dirty_key_surface(void) {
    if (g_search_open) {
        ui_rect p = search_panel_rect();
        dirty_add_padded(&p, 18);
        return;
    }
    if (g_focus >= 0 && g_wins[g_focus].open) {
        dirty_window(g_focus);
        return;
    }
    dirty_all();
}

/* 光标闪烁只影响"带输入框"的表面 */
void dirty_blink_surface(void) {
    if (g_search_open) {
        ui_rect p = search_panel_rect();
        dirty_add_padded(&p, 18);
        return;
    }
    if (g_fm_modal) {
        dirty_window(WIN_FILES);
        return;
    }
    if (g_ed_ask_save) {
        dirty_window(WIN_EDITOR);
        return;
    }
    if (gui_editor_is_open()) {
        dirty_window(WIN_EDITOR);
    }
}

static void pf_account(int full, uint32_t pixels);

void gui_present_all(void) {
    gui_cursor_erase();
    hunt_reset();
    gui_desktop_render();
    hunt_snapshot();
    gui_cursor_draw(g_mx, g_my);
    ui_swap();
}

void gui_present_cursor(void) {
    int old_x = g_cursor_x;
    int old_y = g_cursor_y;

    gui_cursor_erase();
    gui_cursor_draw(g_mx, g_my);

    if (old_x >= 0) {
        vbe_swap_rect((uint16_t)old_x, (uint16_t)old_y,
                      GUI_CURSOR_W, GUI_CURSOR_H);
    }
    vbe_swap_rect((uint16_t)g_mx, (uint16_t)g_my,
                  GUI_CURSOR_W, GUI_CURSOR_H);

    pf_account(0, (uint32_t)GUI_CURSOR_W * GUI_CURSOR_H * 2u);
}

/* ---- 临时呈现统计（验证稳态没有全屏 blit） ---- */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

static uint32_t g_pf_frames = 0;
static uint32_t g_pf_full = 0;
static uint32_t g_pf_pixels = 0;

static void pf_account(int full, uint32_t pixels) {
    g_pf_frames++;
    if (full) g_pf_full++;
    g_pf_pixels += pixels;

    if (g_pf_frames >= 600) {
        kserial_puts("[GUI] frames=");
        kserial_dec32(g_pf_frames);
        kserial_puts(" full=");
        kserial_dec32(g_pf_full);
        kserial_puts(" avg_px=");
        kserial_dec32(g_pf_pixels / g_pf_frames);
        kserial_puts("\r\n");
        g_pf_frames = 0;
        g_pf_full = 0;
        g_pf_pixels = 0;
    }
}

/* ============================================================
 * 合成服务提交（Track 01）
 * ------------------------------------------------------------
 * 把所有需要上屏的矩形整理成一个扁平数组交给 ring3 的 cmpd：
 * 旧光标、脏矩形、拖动快速路径的"额外上屏"、新光标。
 * cmpd 负责裁剪到屏幕、丢弃空矩形、合并相邻矩形，再调用
 * SYS_FB_PRESENT 让内核把后缓冲搬运到显存。
 *
 * 服务不可用或超时返回 0，调用方立刻回退到 dirty_swap_all，
 * 保证任何情况下都不会出现"画面不刷新"。
 * ============================================================ */

#define GUI_PRESENT_RECT_MAX 32

extern int gui_present_service_ready(void);
extern int gui_present_service_submit(const int *rects, int count);

static int gui_present_submit_service(int old_x, int old_y) {
    static int rects[GUI_PRESENT_RECT_MAX * 4];
    int n = 0;

    if (!gui_present_service_ready()) return 0;

    if (old_x >= 0 && n < GUI_PRESENT_RECT_MAX) {
        rects[n * 4 + 0] = old_x;
        rects[n * 4 + 1] = old_y;
        rects[n * 4 + 2] = GUI_CURSOR_W;
        rects[n * 4 + 3] = GUI_CURSOR_H;
        n++;
    }

    {
        int dn = dirty_rect_count();
        for (int i = 0; i < dn && n < GUI_PRESENT_RECT_MAX; i++) {
            ui_rect r;
            dirty_rect_get(i, &r);
            rects[n * 4 + 0] = r.x;
            rects[n * 4 + 1] = r.y;
            rects[n * 4 + 2] = r.w;
            rects[n * 4 + 3] = r.h;
            n++;
        }
    }

    for (int i = 0; i < g_swap_extra_count && n < GUI_PRESENT_RECT_MAX; i++) {
        rects[n * 4 + 0] = g_swap_extra[i].x;
        rects[n * 4 + 1] = g_swap_extra[i].y;
        rects[n * 4 + 2] = g_swap_extra[i].w;
        rects[n * 4 + 3] = g_swap_extra[i].h;
        n++;
    }

    if (n < GUI_PRESENT_RECT_MAX) {
        rects[n * 4 + 0] = g_mx;
        rects[n * 4 + 1] = g_my;
        rects[n * 4 + 2] = GUI_CURSOR_W;
        rects[n * 4 + 3] = GUI_CURSOR_H;
        n++;
    }

    if (n == 0) return 1;
    return gui_present_service_submit(rects, n);
}

/* ============================================================
 * SGDS 双缓冲翻页（桌面呈现）
 * ------------------------------------------------------------
 * 整帧渲染完成后走这里：把本帧绘制的那块扫描面 FLIP 出去，再把
 * 绘制目标切到另一块。
 *
 * 关键是"切指针"而不是"搬像素"：两块扫描面在 virtio 后端各自绑了
 * 一个 device resource（见 virtio_gpu.c 的第二 resource），所以翻页
 * 只需要 SET_SCANOUT。这样既省掉每帧 5.6MB 的整帧搬运，也让上传
 * 变成异步提交——宿主往返与下一帧的 CPU 工作重叠，体感上就是
 * "跟手"。
 *
 * 局部帧（光标、时钟）不切缓冲：绘制目标始终是当前扫描源，脏矩形
 * 直接上传到它自己的 resource 上，屏幕上立刻可见。
 * ============================================================ */

static int g_flip_state = -1;   /* -1 未探测，0 不可用，1 可用 */
static int g_flip_cur = 1;      /* 本帧绘制目标：0 = 槽 0，1 = 槽 1 */
static int g_flip_slots = 1;    /* 可交替的扫描源数量 */

static void gui_flip_zero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;

    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}

/* 探测双缓冲是否可用。返回 1 表示本帧整帧呈现应走 FLIP 路径。
 *
 * 只探测，不切绘制目标：切缓冲的时机必须由"这一帧是不是整帧帧"决定
 * （见 gui_flip_prepare_full_frame）。探测成功的第一帧强制整帧重绘，
 * 否则刚开始画的那块里还是未初始化内容。 */
static int gui_flip_ensure(void) {
    sgds_handle_t h0;
    uint32_t stride;

    if (g_flip_state >= 0) return g_flip_state;
    g_flip_state = 0;

    if (!vbe_is_enabled()) return 0;
    if (vbe_current.bpp != 32u) return 0;

    h0 = sgds_scanout_alloc(0);
    stride = sgds_scanout_stride();
    if (h0 == 0 || stride == 0) return 0;

    /* 带行填充的扫描面在 ABI 1.0 里没有 stride 字段可表达，BIND 会
     * 明确拒绝；这里提前放弃，免得每帧都失败一次再回退。 */
    if (stride != (uint32_t)vbe_current.width * 4u) return 0;

    g_flip_slots = gpu_scanout_slots();
    if (g_flip_slots < 1) return 0;

    g_flip_cur = 0;
    g_flip_state = 1;
    dirty_all();

    printk("[GUI] SGDS flip active: %ux%u, stride %u, slots %d, "
           "buffers 0x%x/0x%x\n",
           (unsigned)vbe_current.width, (unsigned)vbe_current.height,
           (unsigned)stride, g_flip_slots,
           (unsigned)sgds_alloc_va(h0),
           (unsigned)((g_flip_slots >= 2)
                          ? sgds_alloc_va(sgds_scanout_alloc(1)) : 0));
    return 1;
}

/* 整帧帧开始前调用：把绘制目标切到另一块扫描面。
 *
 * 交替只在整帧帧发生——整帧重绘会覆盖新块的全部像素，所以切过去
 * 不会露出旧内容；局部帧必须留在"当前正在显示的那块"上，否则脏矩形
 * 只能覆盖一部分，其余区域会把两帧前的画面显示出来（残影）。
 * 这样两块的内容始终与屏幕一致，不需要任何整帧拷贝。 */
static void gui_flip_prepare_full_frame(void) {
    uint32_t va;

    if (!gui_flip_ensure()) return;
    if (g_flip_slots < 2) return;

    g_flip_cur ^= 1;
    va = sgds_alloc_va(sgds_scanout_alloc((uint32_t)g_flip_cur));
    if (va == 0) return;
    vbe_set_backbuffer_slot((uint32_t *)(uintptr_t)va,
                            sgds_scanout_stride(), g_flip_cur);
    /* 新块先等于上一帧：之后整帧重绘只改真正变化的地方，呈现时按行
     * diff 上传的行带才最小。不拷贝的话新块里是两帧前的内容，diff
     * 会把整屏都判成"变了"，等于退回整屏上传。 */
    vbe_copy_front_to_back();
    vbe_clear_clip();
}

/* 整帧呈现走 FLIP。返回 1 表示已呈现，0 表示 SGDS 不可用（调用方回退）。 */
static int gui_flip_present(void) {
    struct sgds_scanout_bind bind;
    struct sgds_flip flip;
    sgds_handle_t cur;

    if (!gui_flip_ensure()) return 0;

    cur = sgds_scanout_alloc((uint32_t)g_flip_cur);
    if (cur == 0 || sgds_scanout_stride() == 0) return 0;

    /* 每帧重新绑定：FLIP 要求"翻的就是已绑定的那块"，绑定校验
     * 同时会确认模式没变。 */
    gui_flip_zero(&bind, (uint32_t)sizeof(bind));
    bind.size = (uint32_t)sizeof(bind);
    bind.scanout_id = 0;
    bind.allocation = cur;
    bind.src_x = 0;
    bind.src_y = 0;
    bind.src_w = vbe_current.width;
    bind.src_h = vbe_current.height;
    bind.mode_w = vbe_current.width;
    bind.mode_h = vbe_current.height;
    bind.format = 0;
    bind.flags = 0;
    if (sgds_scanout_bind(&bind) != 0) return 0;

    gui_flip_zero(&flip, (uint32_t)sizeof(flip));
    flip.size = (uint32_t)sizeof(flip);
    flip.scanout_id = 0;
    flip.allocation = cur;
    flip.wait_queue = SGDS_QUEUE_NONE;
    flip.wait_fence = 0;
    flip.pad = 0;
    if (sgds_flip(&flip) != 0) return 0;

    /* 翻转完成后这一块就是屏幕内容，绘制目标保持不动：跟着到的
     * 局部帧继续在它上面改脏区，两块内容不会分叉。 */
    return 1;
}

void gui_present_dirty(void) {
    int old_x = g_cursor_x;
    int old_y = g_cursor_y;

    /* 双缓冲探测必须在渲染之前：它会把 CPU 绘制目标切到后台块。
     * 放在渲染之后就会出现"画在 A、翻出去的是 B"，首帧必花。 */
    (void)gui_flip_ensure();

    /* 整帧帧才切缓冲：整帧重绘会覆盖新块全部像素，不会露出旧内容；
     * 局部帧留在当前显示块上，两块内容始终与屏幕一致。 */
    if (dirty_is_full()) {
        gui_flip_prepare_full_frame();
    }

    uint32_t t0 = net_now_us();
    gui_cursor_erase();
    hunt_reset();
    if (dirty_is_full()) {
        gui_desktop_render();
    } else {
        gui_render_dirty_surfaces();
    }
    hunt_snapshot();

    gui_cursor_draw(g_mx, g_my);
    uint32_t t1 = net_now_us();

    g_perf_render_us = t1 - t0;
    g_perf_full = dirty_is_full();
    g_perf_dirty_rects = (uint32_t)dirty_rect_count();

    if (dirty_is_full()) {
        /* 整帧呈现优先走 SGDS 双缓冲翻页；不可用时回退到直接 blit。 */
        if (!gui_flip_present()) ui_swap();
        uint32_t t2 = net_now_us();
        g_perf_blit_us = t2 - t1;
        g_perf_dirty_px = (uint32_t)gW * (uint32_t)gH;
        pf_account(1, (uint32_t)gW * (uint32_t)gH);
        return;
    }

    uint32_t px = (uint32_t)GUI_CURSOR_W * GUI_CURSOR_H * 2u;
    int n_rects = dirty_rect_count();
    for (int i = 0; i < n_rects; i++) {
        ui_rect rr;
        dirty_rect_get(i, &rr);
        px += (uint32_t)rr.w * (uint32_t)rr.h;
    }

    /* 优先交给 ring3 合成服务；失败时立刻回退到内核呈现路径。 */
    if (!gui_present_submit_service(old_x, old_y)) {
        dirty_swap_all(old_x, old_y);
    }
    uint32_t t2 = net_now_us();
    g_perf_blit_us = t2 - t1;
    g_perf_dirty_px = px;
    pf_account(0, px);
}

/* ---- 拖动窗口快速路径 ----
 * 窗口内容在拖动过程中不变，直接把上一帧画好的窗口（含阴影）
 * 从旧位置搬到新位置，只重绘让出来的旧背景。nx/ny 由调用方完成
 * 边界钳制。
 *
 * 关键细节：搬移的矩形包含 20px 阴影 padding，而 padding 里同时
 * 混着"窗口周围的旧背景"。如果整块搬到新位置并整块上屏，新位置
 * 的 pad 环就会把旧背景（甚至是旧位置下面那个窗口的像素）当作
 * 阴影贴上去，表现为窗口边缘一圈固定背景的残影。
 * 因此这里只把窗口内部（内缩一圈，避开圆角与边框）当作"可直接
 * 搬移的像素"上屏；pad 环和圆角边缘全部标脏，交给场景重绘按新
 * 位置的真实背景重新合成。 */
void gui_drag_apply(int id, int nx, int ny) {
    if (id < 0 || id >= GUI_WIN_MAX || !g_wins[id].open) return;

    ui_rect *r = &g_wins[id].r;
    int dx = nx - r->x;
    int dy = ny - r->y;
    if (dx == 0 && dy == 0) return;

    int pad = GUI_SHADOW_PAD;
    ui_rect oldp = { r->x - pad, r->y - pad, r->w + pad * 2, r->h + pad * 2 };
    ui_rect newp = { nx - pad, ny - pad, r->w + pad * 2, r->h + pad * 2 };

    /* 光标像素不能跟着窗口搬走，否则新位置会留下残影 */
    gui_cursor_erase();

    vbe_back_blit_move(oldp.x, oldp.y, oldp.w, oldp.h, dx, dy);
    r->x = nx;
    r->y = ny;

    /* 旧位置与新位置不重叠的部分需要恢复背景 */
    dirty_add_rect_sub(&oldp, &newp);

    /* 新位置的 pad 环 + 圆角边缘必须按新背景重绘；窗口内部保持
     * 搬移过来的像素，单独走"只上屏"通道。内缩量取圆角半径
     * （16px），保证圆角与边框完全落在重绘环里。 */
    int inset = 16;
    int iw = r->w - inset * 2;
    int ih = r->h - inset * 2;

    if (iw > 0 && ih > 0) {
        ui_rect keep = { nx + inset, ny + inset, iw, ih };
        dirty_add_rect_sub(&newp, &keep);
        gui_present_extra_add(keep.x, keep.y, keep.w, keep.h);
    } else {
        /* 窗口太小（理论上不会出现），退回整块上屏 */
        gui_present_extra_add(newp.x, newp.y, newp.w, newp.h);
    }
}

/* 拖动基准：模拟窗口连续右移，每步走真实的拖动快速路径。
 * 用于量化拖动优化前后的帧耗时。 */
void gui_bench_drag(int n) {
    extern void printk(const char *fmt, ...);
    if (n < 1) n = 1;

    int id = -1;
    for (int i = 0; i < GUI_WIN_MAX; i++) {
        if (g_wins[i].open && !g_wins[i].minimized) { id = i; break; }
    }
    if (id < 0) {
        printk("dragbench: no open window\n");
        return;
    }

    ui_rect *r = &g_wins[id].r;
    int right = gui_work_right() - 4;
    int left = gui_work_left();
    int dir = 8;
    uint32_t sum = 0, mn = 0xFFFFFFFFu, mx = 0;
    uint32_t render_sum = 0, blit_sum = 0;
    int steps = 0;

    for (int k = 0; k < n; k++) {
        int nx = r->x + dir;
        if (nx + r->w > right) {
            dir = -8;
            nx = r->x + dir;
        }
        if (nx < left) {
            dir = 8;
            nx = r->x + dir;
        }
        int dx = nx - r->x;
        if (dx == 0) continue;

        dirty_reset();
        uint32_t t0 = net_now_us();
        gui_drag_apply(id, nx, r->y);
        dirty_compact();
        gui_present_dirty();
        uint32_t d = net_now_us() - t0;

        sum += d;
        render_sum += g_perf_render_us;
        blit_sum += g_perf_blit_us;
        if (d < mn) mn = d;
        if (d > mx) mx = d;
        steps++;
    }

    if (steps == 0) {
        printk("dragbench: no movement\n");
        return;
    }

    uint32_t avg = sum / (uint32_t)steps;
    uint32_t render_avg = render_sum / (uint32_t)steps;
    uint32_t blit_avg = blit_sum / (uint32_t)steps;
    printk("dragbench: %d steps avg=%uus min=%uus max=%uus "
           "render=%uus blit=%uus win=%dx%d\n",
           steps, (unsigned)avg, (unsigned)mn, (unsigned)mx,
           (unsigned)render_avg, (unsigned)blit_avg,
           (int)r->w, (int)r->h);

    extern void kserial_puts(const char *s);
    extern void kserial_dec32(uint32_t v);
    kserial_puts("[DRAGBENCH] avg=");
    kserial_dec32(avg);
    kserial_puts("us min=");
    kserial_dec32(mn);
    kserial_puts("us max=");
    kserial_dec32(mx);
    kserial_puts("us render=");
    kserial_dec32(render_avg);
    kserial_puts("us blit=");
    kserial_dec32(blit_avg);
    kserial_puts("us\r\n");
}

/* 窗口重绘基准：把一个已打开窗口的区域反复重绘 + 上屏。
 * 拖动窗口每步走的就是这条路径，用它可以在同一环境下对比
 * 平滑字形 / 点阵字形，不受宿主负载波动影响。 */
void gui_bench_win_redraw(int n) {
    extern void printk(const char *fmt, ...);
    if (n < 1) n = 1;

    int id = -1;
    for (int i = 0; i < GUI_WIN_MAX; i++) {
        if (g_wins[i].open && !g_wins[i].minimized) { id = i; break; }
    }
    if (id < 0) {
        printk("winbench: no open window\n");
        return;
    }

    ui_rect r = g_wins[id].r;
    uint32_t sum = 0, mn = 0xFFFFFFFFu, mx = 0;

    for (int k = 0; k < n; k++) {
        dirty_reset();
        dirty_add_rect(&r);
        uint32_t t0 = net_now_us();
        gui_present_dirty();
        uint32_t d = net_now_us() - t0;
        sum += d;
        if (d < mn) mn = d;
        if (d > mx) mx = d;
    }

    uint32_t avg = sum / (uint32_t)n;
    printk("winbench: %d redraws avg=%uus min=%uus max=%uus win=%dx%d\n",
           n, (unsigned)avg, (unsigned)mn, (unsigned)mx, (int)r.w, (int)r.h);

    /* GUI 终端会接管 printk，串口另发一份便于自动化读取。 */
    extern void kserial_puts(const char *s);
    extern void kserial_dec32(uint32_t v);
    kserial_puts("[WINBENCH] avg=");
    kserial_dec32(avg);
    kserial_puts("us min=");
    kserial_dec32(mn);
    kserial_puts("us max=");
    kserial_dec32(mx);
    kserial_puts("us\r\n");
}
